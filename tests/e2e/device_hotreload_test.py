#!/usr/bin/env python3
"""device_hotreload_test.py - verify hot reload on a REAL OpenWrt device

[意图] 证明 V1 最硬的那条承诺:**改 hints/ 或 acl/ 下的文件不需要重启 mcpd**。
     单元测试无法证明它(inotify + uloop + 文件系统是三个 stub 覆盖不到的东西),
     所以这条必须在真实设备上跑。

[用法] 在能执行 `pct exec <vmid>` 的宿主机上运行:
         python3 device_hotreload_test.py <vmid> [mcpd 命令...]
       默认 mcpd 命令为 /usr/sbin/mcpd -v -f。

[设计教训] 本脚本的第一版"注入" ACL 规则后从不回读文件,于是注入与移除两步都成了
     静默空操作,测试却报告"热重载失效"。分不清"什么都没发生"与"功能坏了"的测试
     没有价值 —— 因此 write_acl() 现在一定回读校验。
"""
import base64
import json
import subprocess
import sys
import time

ACL_PATH = "/usr/share/mcp/acl/core/99-hotreload-test.json"
DENY_UCI_GET = {
    "version": "1.0",
    "source": "core",
    "rules": [],
    "deny": [{"match": {"object": "uci", "method": "get"}, "access": "deny"}],
}

fails = 0
checks = 0


def check(cond, label, detail=""):
    global fails, checks
    checks += 1
    print(("  ok   " if cond else "  FAIL ") + label
          + ("" if cond or not detail else f"  -- {detail}"))
    if not cond:
        fails += 1


class Device:
    def __init__(self, vmid, cmd):
        self.vmid = vmid
        self.cmd = cmd

    # Staging file on the host, transferred with `pct push`.
    STAGE = "/tmp/_mcpd_acl_stage.json"

    def pct(self, *args):
        return subprocess.run(["pct", "exec", str(self.vmid), "--", *args],
                              capture_output=True, text=True)

    def write_acl(self, payload):
        """Transfer with `pct push`, then READ IT BACK.

        [Why not a shell here-doc / 为什么不用 shell 重定向] The first version
        wrote the file with `pct exec ... sh -c "printf ... > file"` and the
        write silently did not land -- so the test reported "hot reload is
        broken" when in fact nothing had been changed. `pct push` hands the
        bytes to PVE directly and involves no shell parsing at all.
        第一版用 `pct exec ... sh -c "printf ... > file"` 写文件,写入静默失败,
        于是测试报告"热重载失效",而实际什么都没改。`pct push` 把字节直接交给
        PVE,完全不经过 shell 解析。

        [Why read back / 为什么回读] Without verification, a failed write is
        indistinguishable from a broken feature. 不回读就无法区分写入失败与功能
        失效。
        """
        with open(self.STAGE, "w") as fh:
            json.dump(payload, fh)

        r = subprocess.run(["pct", "push", str(self.vmid), self.STAGE,
                            ACL_PATH], capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"pct push failed: {r.stderr.strip()}")

        got = self.pct("cat", ACL_PATH).stdout
        if "uci" not in got:
            raise RuntimeError(f"ACL injection did not land: {got!r}")
        return got

    def remove_acl(self):
        self.pct("rm", "-f", ACL_PATH)
        left = self.pct("cat", ACL_PATH).stdout
        if left.strip():
            raise RuntimeError(f"ACL removal did not land: {left!r}")


class Srv:
    """The MCP server, reachable through the device's own entry command."""

    def __init__(self, cmd):
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL, bufsize=0)
        self.n = 1

    def call(self, method, params=None, notify=False):
        m = {"jsonrpc": "2.0", "method": method}
        if not notify:
            m["id"] = self.n
            self.n += 1
        if params is not None:
            m["params"] = params
        self.p.stdin.write((json.dumps(m) + "\n").encode())
        self.p.stdin.flush()
        if notify:
            return None
        line = self.p.stdout.readline()
        return json.loads(line.decode()) if line else None

    def close(self):
        self.p.kill()
        self.p.wait()


def tool_text(resp):
    res = (resp or {}).get("result") or {}
    if res.get("isError"):
        return None
    content = res.get("content") or [{}]
    return content[0].get("text", "")


def uci_get_proto(srv):
    """Returns the value, or None when refused."""
    txt = tool_text(srv.call("tools/call", {
        "name": "uci_get", "arguments": {"key": "network.lan.proto"}}))
    return None if txt is None else json.loads(txt).get("value")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2

    vmid = sys.argv[1]
    cmd = sys.argv[2:] or ["/usr/sbin/mcpd", "-v", "-f"]
    dev = Device(vmid, cmd)

    dev.remove_acl()
    srv = Srv(cmd if len(sys.argv) > 2 else
              ["pct", "exec", str(vmid), "--", *cmd])
    try:
        srv.call("initialize", {"protocolVersion": "2025-06-18",
                                "capabilities": {},
                                "clientInfo": {"name": "hotreload", "version": "1"}})
        srv.call("notifications/initialized", notify=True)

        v = uci_get_proto(srv)
        check(v is not None, f"uci_get network.lan.proto works (value={v!r})")

        txt = tool_text(srv.call("tools/call", {
            "name": "uci_show", "arguments": {"config": "network"}}))
        check(bool(txt) and "lan" in txt,
              "uci_show network returns the real config tree")

        # --- inject a deny rule at runtime ---
        dev.write_acl(DENY_UCI_GET)
        time.sleep(1.0)          # inotify debounce is 200 ms
        check(uci_get_proto(srv) is None,
              "deny rule added at runtime takes effect WITHOUT restarting mcpd")

        # --- remove it again ---
        dev.remove_acl()
        time.sleep(1.0)
        check(uci_get_proto(srv) is not None,
              "removing the rule restores access WITHOUT restarting mcpd")

        # --- the ubus reload entry point exists ---
        r = dev.pct("ubus", "call", "mcpd", "reload")
        check(r.returncode == 0, "ubus call mcpd reload succeeds",
              r.stderr.strip())
    finally:
        dev.remove_acl()
        srv.close()
        dev.pct("killall", "mcpd")

    print(f"\n{checks - fails}/{checks} hot-reload checks passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
