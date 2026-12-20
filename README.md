# openwrt-shellmcp

**把 MCP 做成 ubus/uci 的通用壳程序。**

不要求每个 OpenWrt 软件包适配 MCP。`mcpd` 把 OpenWrt 原生的 `ubus` 与 `uci`
能力统一暴露给 AI 客户端 —— 任何注册了 ubus 对象的软件包,自动就能被 AI 发现和调用。

## 项目仓库

- 主仓库:[FeiGenb/openwrt-shellmcp](https://github.com/FeiGenb/openwrt-shellmcp)
- 共享 ACL 规则:[FeiGenb/openwrt-shellmcp-acl](https://github.com/FeiGenb/openwrt-shellmcp-acl)
- 共享 Hints:[FeiGenb/openwrt-shellmcp-hints](https://github.com/FeiGenb/openwrt-shellmcp-hints)

```
AI 客户端 (DSH / Claude Desktop / VSCode Copilot)
     │  MCP over stdio (JSON-RPC 2.0)
┌────▼──────────────────────────────────────────┐
│ mcpd  (单二进制,~64 KB stripped)              │
│  ├── 传输层   stdio(零 uloop 依赖,可测试)     │
│  ├── 协议层   MCP 握手 / 版本协商 / 方法分发    │
│  ├── 工具层   12 个工具 + 插件工具 + schema 驱动校验 │
│  ├── ACL 引擎 分层优先级,默认拒绝              │
│  ├── Hints    语义叠加(只影响理解,不影响权限)  │
│  └── 热重载   inotify / 轮询 / SIGHUP / ubus    │
└────┬──────────────────────────────────────────┘
     │  libubus / rpcd 的 uci ubus 对象
   OpenWrt 系统
```

## 为什么是"壳程序"

每个包自己实现一套 MCP 适配,等于把 N 份重复劳动塞进固件。而 ubus 已经是
OpenWrt 的统一 RPC 层 —— 已经有几百个软件包在上面注册了对象。`mcpd` 只做一件事:
把这层现成的能力翻译成 MCP。

## 安全模型(两条独立的线)

| | 作用 | 能否被 AI 改 |
|:---|:---|:---|
| `acl/` | **唯一授权依据**,决定 AI 能做什么 | **否**。只能生成待批准条目,由用户显式确认 |
| `hints/` | 语义说明,决定 AI 理解成什么 | 可以提议,写入 `hints/auto/` 后立即生效 |

优先级由数据结构固化,不靠约定:

```
① any deny (core 或 auto)   ← 最高,永不可覆盖
② core confirm              ← 压过 auto allow:原作者要求的人工确认,
③ auto 规则                   不会被"用户批准的 auto 规则"悄悄免掉
④ core allow
   未命中任何规则            ← 默认拒绝
```

**默认拒绝是这里最重要的属性**:漏写一条规则的后果是"AI 用不了",绝不会是
"AI 拿到了未授权能力"。新增 ubus 对象或新增工具都不会自动开洞。

## 规则文件格式

`acl/{core,auto}/` 下是纯文本规则,**一行一条**,便于 diff 与代码评审:

```
read   network.interface.*   status
write  network.interface.*   renew   confirm   # 会短暂断网,必须人工确认
deny   system                reboot
```

- 三列必填:`<access> <object-glob> <method-glob>`;`access` ∈ `read` | `write` | `deny`
- 可选的第四个 token 是 `confirm`(标记为必须人工确认)
- `#` 之后是说明文字;整行 `#` 注释与空行忽略
- glob 支持 `*` 与 `?`;**层由所在目录决定**(`acl/core` → core,`acl/auto` → auto)
- 格式错误的行会告警并**整行跳过**,不会被部分执行
- 旧的 JSON 规则文件仍可读取,可与 `.acl` 混放在同一目录

### 规则库与导入

`acl/auto/<库名>/` 就是一个**规则库**:子目录里的 `*.acl`(或 `.json`)会被
递归加载(最多 2 层),目录内条目按名称排序处理,顺序在所有设备上一致。

安装/移除用运维侧的 `mcp-acl-import`(刻意**不是** MCP 工具 —— 安装规则库要写
`acl/auto/`,这个目录 AI 客户端不能写):

```sh
mcp-acl-import check  ./my-rules         # 只校验并打印规则,不安装
mcp-acl-import add    ./my-rules         # 校验通过后安装为 auto/my-rules/
mcp-acl-import add    ./some.acl friend  # 单文件也能装,指定库名
mcp-acl-import list
mcp-acl-import remove my-rules

mcp-acl-import reference my-rules primary   # 加入 libraries.conf 的 primary 段
mcp-acl-import unreference my-rules         # 从清单移除(库保留,但不再加载)
```

校验用的是 mcpd 自己的解析器(`mcpd --check-acl DIR`),不会与加载器产生偏差;
有格式错误行时拒绝安装,暂存目录自动清理。每次 add/remove 后自动
`ubus call mcpd reload`。第三方规则库「放对位置」即可生效:把子目录拷进
`acl/auto/` 就行,脚本只是替你做校验与原子安装。

**加载顺序清单 `acl/auto/libraries.conf`**:文件存在时,只有其中列出的库会被
加载 —— 先按行序加载全部 `primary`,再按行序加载全部 `fallback`(同层先匹配者
胜出);未列出的库被忽略。文件不存在时按库名排序加载所有子目录(兼容旧行为)。
`mcp-acl-import add` 在清单存在时自动追加 `fallback <name>`,`remove` 删除对应行。
LuCI 的 Rule libraries 页面也能可视化地调整这个顺序。

### 从仓库同步规则库与 Hint 库(`mcp-sync`)

`mcp-sync` 让路由器按运维配置拉取规则库/提示库并**校验后原子应用**,
适合放进定时任务或 procd 服务;它同样刻意不是 MCP 工具。

```sh
# /etc/mcpd/sync.d/my-rules.conf
KIND=acl                     # acl | hints
NAME=my-rules                # 安装为 auto/<name>/ (默认取配置文件名)
URL=https://github.com/FeiGenb/openwrt-shellmcp-acl
# or a direct archive URL: https://api.github.com/repos/FeiGenb/openwrt-shellmcp-acl/tarball/HEAD
ENABLED=1                    # 0 时 --all/daemon 跳过,显式指定该 conf 仍会执行
SHA256=<可选:归档的 sha256>
TOKEN_FILE=/etc/mcpd/sync.d/acl-my-rules.token   # 私有仓库只读令牌,0600,root 所有
```

```sh
mcp-sync --list              # 列出同步源(绝不打印令牌)
mcp-sync --all               # 同步所有 *.conf
mcp-sync /etc/mcpd/sync.d/my-rules.conf   # 只同步指定源
mcp-sync --preview /etc/mcpd/sync.d/my-rules.conf /tmp/preview  # 只拉取并校验到预览区,不安装、不 reload
mcp-sync --resolve-url <URL> # 查看仓库页面 URL 会被改写成哪个归档地址
mcp-sync --daemon            # 常驻:立即同步一次,随后每 SYNC_INTERVAL 秒一次
```

- `URL` 可填仓库页面地址或归档直链,页面地址按平台自动改写(`mcp-sync --resolve-url URL`
  可预览改写结果,不联网):
  - Forgejo/Gitea/自部署回退:`<scheme>://<host>/api/v1/repos/<owner>/<repo>/archive/main.tar.gz`
    (默认分支按 `main`;若默认分支不是 `main` 请填归档直链)。
  - GitHub:`https://api.github.com/repos/<owner>/<repo>/tarball/HEAD`;
    GitHub Enterprise(`github.*` 主机):`https://<host>/api/v3/repos/<owner>/<repo>/tarball/HEAD`。
  - GitLab(含子组、`gitlab.*` 自部署):`https://<host>/api/v4/projects/<URL 编码后的路径>/repository/archive.tar.gz`。
  - Gitee:`https://gitee.com/<owner>/<repo>/repository/archive/HEAD.tar.gz`。
  - `.tar.gz/.tgz/.tar/.zip` 归档直链与 `file://`/本地路径原样使用。
- 认证头:Gitee/GitHub/Forgejo 使用 `Authorization: token <TOKEN>`,GitLab 使用
  `PRIVATE-TOKEN: <TOKEN>`(由 `mcp-sync --resolve-url` 的 `auth=` 行给出)。
- `KIND=hints` 的归档安装到 `hints/auto/<name>/`(hints 加载器会递归子目录,
  LuCI Status 页也按递归计数)。
- 下载支持 `curl` / `uclient-fetch` / `wget`;私有仓库令牌通过
  请求头发送,不会出现在 URL、命令行参数或日志里(优先 `TOKEN_FILE`;
  文件必须 0600 且 root 所有,`mcp-sync` 会拒绝组/其他用户可读的令牌文件)。
- 归档解压后必须含 `*.acl`/`*.json` 规则文件(或 `*.json` hint),去掉单层顶层
  目录与 README 等噪音,再交给 `mcpd --check-acl` / `mcpd --check-hints` 校验。
  校验或 sha256 失败时**保留原副本**,在 `acl/.sync.XXXXXX` / `hints/.sync.XXXXXX`
  暂存区完成后才原子替换,并 `ubus call mcpd reload`。
- **按设备已安装软件包自动过滤**:仓库根目录可带 `requires.conf`,每行格式为
  `<path-glob> <package> [package ...]`;匹配文件只有在列出的软件包**全部已安装**
  时才同步,未列出的文件视为通用文件始终保留。`mcp-sync` 自动读取
  `/lib/apk/db/installed`(apk,含 `P:` 与 `p:` provides)或
  `/usr/lib/opkg/status`(opkg,含 `Package:` 与 `Provides:`)检测已安装软件包;
  也可用环境变量 `MCP_INSTALLED_PACKAGES_FILE` 指向测试/自定义的包列表或数据库。
  找不到包数据库时会打印警告并保留全部文件(向后兼容)。`requires.conf` 本身
  不会安装到 `/usr/share/mcp`,过滤后一个文件都不剩的库会删除旧的 `auto/<name>`
  副本(避免卸载软件包后残留陈旧规则)。默认数据仓库已用该机制把
  `core/airoha-npu.json` 与 `core/60-airoha-npu-read.acl` 绑定到 `luci-app-airoha-npu`。
- 服务由 procd 托管(`/etc/init.d/mcpd-sync`),`SYNC_INTERVAL` 在
  `/etc/mcpd/sync.conf` 中配置。
- **LuCI 界面**:`Services → MCPd → Repository sync` 提供每个源(ACL / Hints)的
  仓库 URL 输入框(预填默认仓库)、名称、SHA256、只读令牌(可选)、`ENABLED` 开关、
  拉取并预览(**显示校验后取到的每个规则/Hint 文件内容**,不安装)以及立即同步;
  已配置来源可单项同步/启停/删除。令牌由后端写入 `/etc/mcpd/sync.d/` 下 0600
  的独立文件,配置文件只写 `TOKEN_FILE`,列表与界面永不回显令牌。

#### 私有仓库来源与令牌安全

私有仓库**不需要**在 URL 里拼用户名/密码/令牌;URL 照常填仓库页面地址或归档地址,
令牌单独填在 `Access token` 字段(或 `TOKEN_FILE`):

1. 生成只读令牌:Forgejo/Gitea 在 **Settings → Applications → Generate new token**
   (Forgejo `read:repository`;Gitea `repo` 只读);GitHub 用 fine-grained token 仅授
   **Contents: read**;GitLab 用 `read_repository` 权限;Gitee 用仓库读取权限。
2. LuCI:`Services → MCPd → Repository sync`,在对应卡片填写:
   - **Download URL**:例如 `https://github.com/FeiGenb/openwrt-shellmcp-acl`
     (仓库页面地址,后端按平台改写成归档 API;GitHub/GitLab/Gitee 写法相同;
     也可直接填归档地址)。
   - **Access token (optional)**:粘贴上一步生成的只读令牌。
   - 点 **Pull and preview** 确认能取到规则文件,再点 **Save source** 或
     **Save and sync now**。保存后令牌存入
     `/etc/mcpd/sync.d/{acl,hints}-<名称>.token`(0600,仅 root),配置文件只记录
     `TOKEN_FILE` 路径;之后编辑时令牌框留空即可保留旧令牌。
3. 手工配置文件等价写法:

   ```sh
   # /etc/mcpd/sync.d/my-private-rules.conf
   KIND=acl
   NAME=my-private-rules
   URL=https://github.com/FeiGenb/openwrt-shellmcp-acl
   ENABLED=1
   TOKEN_FILE=/etc/mcpd/sync.d/acl-my-private-rules.token
   ```

   令牌文件内容只有令牌本身,目录 0700、文件 0600、root 所有:
   `install -d -m 700 /etc/mcpd/sync.d && umask 077 && printf '%s' '<TOKEN>' > /etc/mcpd/sync.d/acl-my-private-rules.token && chmod 600 /etc/mcpd/sync.d/acl-my-private-rules.token`。
   `mcp-sync` 在读取前检查 0600 与 root 属主,不合规直接拒绝。

- **关于加密存储**:OpenWrt 上 `mcp-sync`、rpcd/LuCI 与所有配置都跑在 root 下,
  任何本机可解密的密钥最终也对 root 可读,加密文件在"防 root"上没有额外收益,
  还引入解密失败/密钥丢失风险。因此这里不引入伪加密,而是做真实有效的边界:
  0700 目录 + 0600(root)令牌文件由 `mcp-sync` 强制校验;令牌绝不进 URL、
  配置文件、日志、命令行参数(curl 经 stdin 的 `-K -` 传头);LuCI 永不回显。
  若需要更强隔离,应使用**最小权限令牌 + 定期轮换 + HTTPS + SHA256 固定**,
  或把同步放在独立低权限账户/外部密钥管理系统;在单 root 设备上加密令牌文件
  并不能抵御 root 被攻破。
- 仓库页面 URL 默认按 Branch `main` 改写(Forgejo/Gitea);其它分支/非标准托管
  直接填归档直链(支持 `.tar.gz`/`.tgz`/`.tar`/`.zip`)。
- 令牌通过 `Authorization: token <TOKEN>`(GitLab:`PRIVATE-TOKEN`)请求头发送:
  不会写入 URL、conf 或日志;curl 路径用 stdin 配置文件(`-K -`)传头,
  也不出现在进程参数中。
- `file:///path/archive.tar.gz` 与本地路径不需要令牌,适合离线测试。

## 构建

### 开发机(单元测试 + stdio 端到端)

```bash
./scripts/fetch-devdeps.sh    # 免 root 取 json-c 开发头(apt-get download + dpkg-deb -x)
make test                     # 单元测试
make host                     # 开发机服务器(后端为 tests/stubs 替身)
make e2e                      # 真实子进程 + 真实管道的 stdio 端到端
```

### OpenWrt(交叉编译)

仓库根**同时就是 feed 根**(`mcpd/` 与 `mcp-hints-core/` 各是一个包目录),
因此可以直接用 `src-link` 挂载。以下流程已在真实 OpenWrt 源码树上跑通:

> `mcp-hints-core/files/acl` 与 `mcp-hints-core/files/hints` 是两个 git 子模块
> (公开仓库 [openwrt-shellmcp-acl](https://github.com/FeiGenb/openwrt-shellmcp-acl) /
> [openwrt-shellmcp-hints](https://github.com/FeiGenb/openwrt-shellmcp-hints))。克隆后、
> 交给 OpenWrt 构建树之前先执行 `git submodule update --init --recursive`。

```bash
# 在 OpenWrt 源码树中,路径指向本仓库根(绝对路径)
echo "src-link shellmcp /absolute/path/to/openwrt-shellmcp" >> feeds.conf
./scripts/feeds update shellmcp
./scripts/feeds install -a -p shellmcp

make menuconfig
#   Utilities  ->  MCP  ->  mcpd
#   Utilities  ->  MCP  ->  mcp-hints-core
#   LuCI       ->  Applications  ->  luci-app-mcpd
#       └─ MCP core hints:四个 hint 集合可独立勾选
#          (acl/core 下的 ACL 是安全底线,不受菜单控制,始终安装)

# luci-app-mcpd 的 LUCI_DEPENDS 显式列出全部运行期依赖
# (luci-base、mcpd、mcp-hints-core、rpcd、rpcd-mod-*、ucode、ucode-mod-*、
#  liblucihttp-ucode 等),不需要手动一个个勾选后端。

make package/feeds/shellmcp/mcpd/compile V=s
make package/feeds/shellmcp/mcp-hints-core/compile V=s
make package/feeds/shellmcp/luci-app-mcpd/compile V=s
ls bin/packages/*/shellmcp/
```

> **包格式取决于 OpenWrt 版本**:25.12 起默认用 `apk`,更早的版本用 `opkg`/`.ipk`。
> 本项目实测环境产出的是 `mcpd-0.1.0-r1.apk`。

### 纯数据包的一个坑

`mcp-hints-core` **必须**显式定义 `Build/Compile`(哪怕只是 `true`)。OpenWrt 默认的
`Build/Compile` 会在空的 `PKG_BUILD_DIR` 里执行 `make` 并以
`No targets specified and no makefile found` 失败。这个失败在裸交叉 gcc 构建下完全
不可见 —— 只有让真正的构建系统处理这个包才会暴露。

## 部署

```bash
apk add --allow-untrusted mcpd-*.apk mcp-hints-core-*.apk   # OpenWrt 25.12+
# 旧版(opkg):opkg install mcpd_*.ipk mcp-hints-core_*.ipk
```

安装后:

| 路径 | 内容 |
|:---|:---|
| `/usr/sbin/mcpd` | 主程序 |
| `/usr/sbin/mcp-acl-import` | 规则库安装/移除/查看工具(运维侧) |
| `/usr/sbin/mcp-sync` | 从配置好的仓库同步规则库与 Hint 库(运维侧) |
| `/etc/init.d/mcpd-sync` | procd 服务:按 `SYNC_INTERVAL` 周期性执行 `mcp-sync` |
| `/etc/mcpd/sync.d/*.conf` | 同步源配置(每个文件一个源) |
| `/etc/mcpd/sync.conf` | `SYNC_INTERVAL=<秒>`,默认 21600 |
| `/usr/share/mcp/hints/core/` | 随包发布的语义说明 |
| `/usr/share/mcp/hints/auto/` | AI 提议 + 用户批准后固化 |
| `/usr/share/mcp/acl/core/` | **安全底线**,不可被 auto 覆盖 |
| `/usr/share/mcp/acl/auto/` | 用户批准后的追加规则,以及 `auto/<库名>/` 规则库 |

`mcpd` 由 AI 客户端以子进程方式启动(stdio 传输),因此不需要 init 脚本。

### 接入 MCP 客户端

客户端配置里加一条 stdio server 即可,例如:

```json
{
  "mcpServers": {
    "openwrt": { "command": "/usr/sbin/mcpd", "args": ["-f"] }
  }
}
```

## LuCI 界面(`luci-app-mcpd`)

```bash
apk add --allow-untrusted luci-app-mcpd-*.apk   # 依赖 luci-base + mcpd
```

菜单在 **Services → MCPd**,五个标签页:

| 页面 | 说明 |
|:---|:---|
| Rule files | 查看/编辑/另存/删除 `acl/core` 与 `acl/auto` 下的规则文件;保存前会先跑 `mcpd --check-acl`,非法内容原样报错 |
| Approvals | 审批队列(`confirm` 规则触发的请求):列表、批准(可选有效期)、拒绝 |
| Rule libraries | 创建/删除规则库(`acl/auto/<库名>/`),编辑库内文件,导出/导入 JSON bundle,可视化调整 `libraries.conf` 加载顺序 |
| Repository sync | 为 ACL 与 Hints 填写仓库地址(预填默认公开仓库)、名称、SHA256、只读令牌、启停开关;**拉取并预览**校验后的规则/Hint 文件内容(不安装),保存来源、立即同步、启停或删除已有来源 |
| Status | mcpd 是否存在、core 规则数与格式错误数、hints(递归计数)/plugins 数、待批数 |

后端是 rpcd 的 ucode 插件 `luci.mcpd`(不是 mcpd 自己开的端口):
读写文件在 rpcd 侧完成,写完调用 `ubus call mcpd reload` 让 mcpd 热重载。
页面权限依赖 `luci-app-mcpd` 访问组(LuCI ACL `acl.d`),未登录 403。
`luci-app-mcpd` 的包依赖显式包含 **luci-base、mcpd、mcp-hints-core、rpcd、
rpcd-mod-file/luci/ucode、cgi-io、ucode、ucode-mod-fs/log/uci/ubus/html、
liblucihttp-ucode**,安装它不需要再手动勾选后端服务。

中文界面由单独的翻译包 `luci-i18n-mcpd-zh-cn` 提供(源码在
`luci-app-mcpd/po/zh_Hans/mcpd.po`,由 `luci.mk` 自动生成;菜单与界面字符串
覆盖完整)。在「System → System → Language and Style」选择
「简体中文 (Simplified Chinese)」后生效。

## 配置热重载(硬性需求)

**增删改 `hints/` 或 `acl/` 下的任何文件,都不需要重启 mcpd。**

| 机制 | 触发 | 说明 |
|:---|:---|:---|
| inotify | 文件增删改 | 200 ms 去抖,一次编辑器保存 = 一次重载 |
| 轮询 | 每 3 s | inotify watch 耗尽时的兜底,靠指纹比对避免无谓重载 |
| `SIGHUP` | 手动 | 任何情况下都可用 |
| `ubus call mcpd reload` | 手动 / 包钩子 | 安装即注册、卸载即移除 |

重载是**先建新表、再换指针、最后释放旧表**:任何一步失败都让原配置完好无损地继续服务。

## 部署到库 ABI 版本不同的设备

`mcpd` 动态链接 base system 的库,而 OpenWrt 的库 soname **带版本**
(如 `libubox.so.20260523`)。若目标固件比你手上的构建树更旧,直接装 `.apk`
会因依赖不满足被拒,拷二进制也加载不起来。

解决办法是只为目标 ABI 编译 `libubox`/`libubus` 两个库,再用它们的头文件重编
`mcpd`,使 NEEDED 指向设备**本来就有的** soname —— **不必往设备塞任何库**。
完整步骤、两个坑(host pkg-config 包装脚本、`-DABIVERSION`)与验证结果见
[docs/DESIGN.md](docs/DESIGN.md) §13。

已在真实路由器上验证:`ubus_list` 看到 64 个对象、真实 uci 值、ACL 拒绝生效、
关闭 stdin 后干净退出。卸载:`rm -f /usr/sbin/mcpd && rm -rf /usr/share/mcp`。

## 测试

```bash
make test                # 5 个单元测试程序 + 规则库脚本测试 + 同步脚本测试 + LuCI 模块契约检查
make e2e                 # stdio 端到端断言(开发机,替身后端)
make sdk-verify          # 用官方 MCP SDK 做互操作验证(开发机)
make sdk-verify-device   # 同一个 SDK 脚本驱动真实 OpenWrt(需 LXC 测试底座)
```

自查脚本是我们自己写的,只能证明 mcpd 与我们对规范的理解一致;
`sdk-verify` 用的是 `@modelcontextprotocol/client`(官方 TypeScript SDK),
它通过才说明实现对第三方成立。详见 [tests/e2e/README.md](tests/e2e/README.md)。

端到端脚本也可单独对设备运行:

```bash
python3 tests/e2e/mcp_stdio_test.py /usr/sbin/mcpd
```

## 工具

| 工具 | 说明 |
|:---|:---|
| `ubus_list` | 列出所有 ubus 对象(附 hints 语义旁路映射) |
| `ubus_describe` | 获取对象方法签名 |
| `ubus_call` | 调用方法,**权限由 ACL 按目标对象/方法判定** |
| `uci_get` | 读取单个配置值 |
| `uci_show` | 导出配置文件或整棵配置树 |
| `uci_set` | 暂存配置值(不落盘) |
| `uci_commit` | 提交落盘;**默认开启回滚窗口**(`rollback`/`timeout`) |
| `uci_apply` | 应用并重载服务;默认回滚窗口(`rollback`/`timeout`) |
| `uci_confirm` | 人工确认,取消待执行回滚 |
| `uci_revert` | 丢弃尚未提交的暂存变更 |
| `mcp_propose_hint` | 写 `hints/auto/`,只影响语义理解 |
| `mcp_propose_acl` | 暂存规则提议到 `acl/pending/`,**不生效**,需人工批准 |

此外,`/usr/share/mcp/plugins/*.json` 中声明的**插件工具**会被自动追加到
`tools/list`(形态 A:声明式,由 `mcpd` 执行并过同一道 ACL 关,ACL 主体是
`plugin.<插件名>` + 工具名)。

### 审批队列(`confirm` 规则)

ACL 规则带上 `confirm` 时,该调用**不会执行**:mcpd 把它暂存为
`acl/pending/approval-<id>.json`,并把 id 返回给客户端。人工批准后,客户端
用同一调用加 `"approval": "<id>"` 重试才放行(一次性 + 有有效期)。

```bash
mcpd --approvals            # 列出待批与已批请求
mcpd --approve <id>         # 批准(默认 300 s 有效,一次性)
mcpd --deny <id>            # 丢弃
```

审批队列目录可用 `MCPD_ACL_PENDING` 覆盖(默认 `/usr/share/mcp/acl/pending`)。

资源:`ubus://list`、`ubus://object/{name}`、`uci://show`、`uci://config/{name}`
提示:`diagnose_network`、`diagnose_wifi`、`diagnose_firewall`


## 设计文档

完整设计、数据结构、并发模型、以及**对需求书的偏离说明**见
[docs/DESIGN.md](docs/DESIGN.md)。其中一条需要留意:

> 需求书要求静态链接。**staging 中不存在 `libubus.a` / `libuci.a`**
> (上游包只安装共享库),且 `ubus call mcpd reload` 本就要求链接 libubus。
> 因此采用动态链接 base-system 库;被保留的真不变量是
> **不引入基础系统之外的运行时依赖**。

## 许可

MIT
