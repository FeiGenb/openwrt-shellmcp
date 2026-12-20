# 端到端测试

三种客户端,验证的东西不同,不能互相替代。

| 脚本 | 客户端 | 验证什么 |
| :--- | :--- | :--- |
| `mcp_stdio_test.py` | 我们自己写的 Python | 协议面逐项断言;开发机用替身后端,也可指向设备 |
| `device_hotreload_test.py` | 我们自己写的 Python | **热重载**:改 ACL 后立即生效且不重启(必须在真机跑) |
| `device_approval_test.py` | 我们自己写的 Python | **审批队列**:confirm 调用暂存 → 真实 `mcpd --approve` → 放行一次 → 重放拒绝(必须在真机跑) |
| `device_luci_test.py` | 我们自己写的 Python | **luci-app-mcpd 后端**:rpcd ucode 的 `luci.mcpd` 方法、规则库增删改、`libraries.conf` 顺序校验、仓库同步来源与 0600 token 文件、会话 ACL 与页面 200/403(必须在真机跑) |
| `mcp_sync_test.py` | 我们自己写的 Python | **同步脚本**:`mcp-sync` 的归档安装/升级、sha256 与规则校验、拒绝坏配置、`--preview` 预览、`ENABLED=0` 跳过、仓库页面 URL 改写成归档 API、私有仓库 `Authorization: token` 请求头与 401 拒绝、`--list` 不泄露 token、无暂存残留 |
| `sdk_client_verify.mjs` | **官方 MCP SDK** | **互操作**:独立实现是否接受我们的分帧、握手与工具结果 |
| `luci_module_contract_test.mjs` | Node `vm`(LuCI 契约替身) | **LuCI 模块工厂契约**:`view/mcpd/*.js` 必须返回 `baseclass`/`view` 的子类,否则浏览器报 `factory yields invalid constructor` |

## 为什么必须有一个"别人的客户端"

前两个脚本是我们自己写的,它们只能证明 mcpd 与**我们自己**对规范的理解一致。
`sdk_client_verify.mjs` 用的是 `@modelcontextprotocol/client` —— 其它 AI 客户端
所依赖的官方 TypeScript SDK。只有它通过,才说明我们的实现对第三方成立。

## 运行

```bash
make e2e                  # 自查:stdio 逐项断言(开发机,替身后端)
make sdk-verify           # 互操作:官方 SDK vs 开发机构建
make sdk-verify-device    # 互操作:官方 SDK vs 真实 OpenWrt(需 LXC 测试底座)
make luci-check           # LuCI JS 模块工厂契约检查(已包含在 make test 里)
MCPD_SSH_HOST=openwrt python3 tests/e2e/device_approval_test.py  # 审批队列真机验证
MCPD_SSH_HOST=openwrt python3 tests/e2e/device_luci_test.py     # luci-app-mcpd 后端与 ACL 真机验证
```

`mcp_sync_test.py` 已接入 `make test`(`test-sync`),使用本地临时目录与假
`mcpd --check-acl` 桩,不触碰系统路径。

## 官方 SDK 的来源

DSH 自带 `@modelcontextprotocol/client`,脚本按包名 import 它。`make sdk-verify`
会在 `tests/e2e/node_modules/@modelcontextprotocol/` 下自动建符号链接;DSH 装在
别处时用 `make sdk-verify SDK_DIR=<路径>` 覆盖。

## 真机模式的链路

```
node sdk_client_verify.mjs --device
  └─ stdio ─▶ ssh <host>
               └─ <remote command> (e.g. /usr/sbin/mcpd -f or pct exec <vmid> -- /usr/sbin/mcpd -f)
                    └─ libubus / libuci  ─▶ 真实 OpenWrt
```

`--device` 模式跑的是真实 ubus(数十个对象)与真实 `/etc/config`,不是替身。
