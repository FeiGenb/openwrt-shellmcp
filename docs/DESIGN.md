# openwrt-shellmcp 设计文档

> 项目代号 `openwrt-shellmcp`,主程序 `mcpd`。
> 核心理念:**把 MCP 做成 ubus/uci 的通用壳程序** —— 不要求每个 OpenWrt 软件包适配 MCP,
> 而是由 `mcpd` 统一把原生 `ubus`/`uci` 能力暴露给 AI 客户端。
> 任何注册了 ubus 对象的软件包,自动就能被 AI 发现和调用。

> **脱敏说明**:本文档中的内部主机名、私网地址与路径已替换为通用占位符(test-vm / build-host / router / host、RFC 5737 示例地址、`~`),公开仓库链接指向 GitHub。

---

## 0. 设计第一原则:OpenWrt 哲学

本项目所有决策的判据,按优先级排序:

1. **小**(small):内存 < 2 MB、单二进制 < 500 KB、无冗余抽象。
2. **快**(fast):不 fork 进程、不复制大缓冲区、事件驱动而非轮询忙等。
3. **可组合**(composable):传输层/授权层/语义层三者解耦,任一可替换。
4. **可定制**(customizable):hints/ACL 是数据不是代码,用户与 AI 都能改。
5. **不重启**(hot-swappable):配置热重载是硬需求,不是优化项。

与 OpenWrt 基础系统保持同构:`mcpd` 的进程模型、事件循环、日志、包结构,
都照抄 `rpcd` / `netifd` / `ubusd` 的既有做法,而不是另发明一套。

---

## 1. 目录结构

仓库根 **同时就是 OpenWrt feed 根**,因此可以直接用 `src-link` 挂载开发:

```
openwrt-shellmcp/                       # git 仓库根 = OpenWrt feed 根
├── Makefile                            # 本机(Ubuntu)开发构建 + 单元测试(非 OpenWrt)
├── README.md                           # 部署/配置/测试步骤
├── .gitignore
├── docs/
│   ├── DESIGN.md                       # 本文档
│   └── DECISIONS.md                    # 设计决策记录(含对需求书的偏离说明)
│
├── mcpd/                               # 【OpenWrt 包 1】主程序
│   ├── Makefile                        # OpenWrt 包 Makefile(PKG_* 规范)
│   └── src/
│       ├── mcpd.c                      # 入口:uloop 事件循环、stdio 收发行缓冲、信号
│       ├── mcp_log.c/.h                # 日志层(syslog/stderr,绝不 stdout)
│       ├── mcp_util.c/.h               # 通用工具(glob 匹配、文件读取、字符串)
│       ├── jsonrpc.c/.h                # JSON-RPC 2.0 信封:解析 / 序列化 / 错误码
│       ├── mcp_transport.c/.h          # 传输抽象 stdio(V3 的 HTTP/SSE 挂载点)
│       ├── mcp_protocol.c/.h           # MCP 生命周期:握手、版本协商、方法分发
│       ├── mcp_tools.c/.h              # 工具注册表 + tools/list + tools/call 分发
│       ├── mcp_resources.c/.h          # resources/list|read(ubus:// 与 uci:// URI)
│       ├── mcp_prompts.c/.h            # prompts/list|get(diagnose_* 诊断模板)
│       ├── ubus_bridge.c/.h            # libubus 封装:枚举/签名/调用
│       ├── uci_bridge.c/.h             # libuci 封装:读/写/commit/apply
│       ├── acl_engine.c/.h             # ACL 加载 + 分层优先级匹配(唯一授权依据)
│       ├── hints_loader.c/.h           # hints 加载 + inotify/SIGHUP 热重载
│       └── mcp_reload.c/.h             # 重载协调器(hints+ACL 原子换代)
│
├── mcp-hints-core/                     # 【OpenWrt 包 2】hints/ACL 数据集
│   ├── Makefile                        # 含 BusyBox 式 config 菜单
│   └── files/
│       ├── hints/core/{network,wireless,firewall,dhcp}.json
│       └── acl/core/{00-deny-dangerous,10-self-inspection,20-network-read,
│                     30-system-read,40-mcp-meta,50-uci-write}.acl
│
├── tests/
│   ├── unit/                           # 本机单元测试(不依赖 ubus/uci)
│   │   ├── test_jsonrpc.c
│   │   ├── test_protocol.c
│   │   ├── test_pattern.c
│   │   ├── test_acl_engine.c
│   │   └── test_hints_loader.c
│   ├── e2e/
│   │   └── mcp_stdio_test.py           # 最小 x86 stdio 端到端脚本(交付物 6)
│   └── fixtures/                       # 单元测试用 hints/ACL 样本
│
└── scripts/
    ├── fetch-devdeps.sh                # 本机取 json-c 开发头(免 root)
    ├── dev-build.sh                    # 本机构建 + 跑单测
    ├── cross-build.sh                  # 经 build-host 交叉编译出 ipk
    └── lxc-test.sh                     # 在 host LXC 的 OpenWrt 上实测
```

**为什么包源码内嵌(`mcpd/src/`)而不是让包 Makefile 去 git clone?**
开发期改一行代码就要 push 到 Forgejo、改 commit 才能编译,迭代成本高。
`Build/Prepare` 阶段直接 `$(CP) ./src/* $(PKG_BUILD_DIR)/` 是 OpenWrt 里成熟的自包含包模式,
不依赖网络可达性,也符合"可定制"哲学。Forgejo 负责版本管理,不负责供给构建输入。

---

## 2. 模块划分与职责

分四层,**依赖只向下**,不允许反向或跨层回调。

```
        ┌──────────────────────────────────────────────────┐
  L4    │ mcpd.c          进程骨架:uloop/信号/fd 重定向      │
        ├──────────────────────────────────────────────────┤
  L3    │ mcp_protocol.c  MCP 生命周期与分发                 │
        │ mcp_tools.c     ├─ 工具注册表与实现                │
        │ mcp_resources.c ├─ 资源 URI 解析与实现             │
        │ mcp_prompts.c   └─ 诊断提示模板                    │
        ├──────────────────────────────────────────────────┤
  L2    │ jsonrpc.c       JSON-RPC 2.0 信封(无状态)         │
        │ acl_engine.c    授权判定(唯一授权依据)             │
        │ hints_loader.c  语义叠加(只影响描述,不影响权限)     │
        ├──────────────────────────────────────────────────┤
  L1    │ ubus_bridge.c   libubus 封装                      │
        │ uci_bridge.c    libuci 封装                       │
        │ mcp_transport.c 传输抽象                          │
        │ mcp_log.c/mcp_util.c  基础设施                     │
        └──────────────────────────────────────────────────┘
```

| 模块 | 职责 | 明确**不**做 |
| :--- | :--- | :--- |
| `mcpd.c` | uloop 事件循环;stdin 行缓冲;`dup2` 保护 stdout;**不解析协议** | 不含任何 JSON 逻辑 |
| `mcp_log.c` | 统一日志出口(ulog→syslog);持有受保护的 RPC 输出 fd | 不直接写 stdout |
| `mcp_util.c` | glob 匹配、整文件读取、字符串助手 | 不碰协议语义 |
| `jsonrpc.c` | 单行文本 ↔ `struct jsonrpc_msg`;构造 response/error;单行序列化 | 不知道 MCP 方法名 |
| `mcp_protocol.c` | 握手、版本协商、状态机、方法路由、通知处理 | 不知道 ubus/uci |
| `mcp_tools.c` | 工具注册表(静态)、`tools/list` 输出、`tools/call` 参数校验与分发 | **不做权限判定**(交 acl_engine) |
| `mcp_resources.c` | `ubus://`、`uci://` URI 解析与懒加载读取 | 同上 |
| `mcp_prompts.c` | `diagnose_network/wifi/firewall` 提示模板(静态文本) | 不执行诊断本身 |
| `ubus_bridge.c` | `ubus list` / 签名 dump / `ubus call` → JSON 字符串 | 不做 ACL 判定 |
| `uci_bridge.c` | `uci get/show/set/commit/apply/confirm` → JSON | 不做 ACL 判定 |
| `acl_engine.c` | 加载 `acl/{core,auto}/*.acl`(及旧 `*.json`);**分层优先级匹配**;返回 access+confirm | 不改配置、不执行操作 |
| `hints_loader.c` | 加载 `hints/{core,auto}/*.json`;inotify/SIGHUP 触发原子换代 | 不影响权限 |

**关键解耦**:`mcp_tools.c` 里每个工具声明它需要什么权限(`object`/`method` 或 `uci` 路径),
由 `mcp_protocol.c` 在调用前统一问 `acl_engine.c`。这样
"工具新增"与"授权策略"互不干扰 —— 新增工具不会意外获得权限(默认拒绝)。

---

## 3. 数据结构设计

### 3.1 JSON-RPC 信封层(`jsonrpc.h`)

```c
enum jsonrpc_msg_kind {
    JSONRPC_MSG_UNKNOWN = 0,
    JSONRPC_MSG_REQUEST,        /* 有 method + id            */
    JSONRPC_MSG_NOTIFICATION,   /* 有 method,无 id           */
    JSONRPC_MSG_RESPONSE,       /* 有 id,有 result 或 error  */
    JSONRPC_MSG_INVALID,        /* 结构合法 JSON,但不是 2.0 消息 */
};

struct jsonrpc_msg {
    enum jsonrpc_msg_kind kind;
    json_object *root;      /* 拥有引用:整条消息            */
    json_object *id;        /* 借用:指向 root 内部          */
    const char *method;     /* 借用:指向 root 内部          */
    json_object *params;    /* 借用:可能为 NULL             */
};
```

**两个必须记住的约束:**

1. **`id` 保类型**。JSON-RPC 允许 `id` 是数字或字符串(也允许 `null`)。
   把 `id` 统一转成字符串再回发,是最常见的互操作 bug —— 客户端按 `1` 发、
   收到 `"1"` 会匹配不上请求。因此解析后**原样持有 `json_object`**,
   回发时 `json_object_get(id)` 直接用。
2. **序列化必须是 `JSON_C_TO_STRING_PLAIN`**。stdio 传输规定一条消息一行,
   消息体内不得含裸换行。`JSON_C_TO_STRING_PRETTY` 会插入 `\n`,直接破坏传输。
   `-DPRETTY` 之类的调试开关**绝不能**作用于 stdout 通道。

### 3.2 会话上下文(`mcp_protocol.h`)

MCP 是**有状态**协议:握手完成前不得处理业务请求;协商结果决定后续行为。

```c
enum mcp_session_state {
    MCP_SESSION_NEW = 0,    /* 尚未 initialize                        */
    MCP_SESSION_INITIALIZING,/* 已回 initialize,等 initialized 通知      */
    MCP_SESSION_READY,      /* 正常操作态                             */
    MCP_SESSION_CLOSING,    /* 收到 shutdown / stdin EOF              */
};

struct mcp_client_capabilities {
    bool roots;
    bool roots_list_changed;
    bool sampling;
    bool elicitation;
};

struct mcp_session {
    enum mcp_session_state state;
    char protocol_version[16];        /* 协商结果,如 "2025-06-18" */
    char client_name[64];
    char client_version[32];
    struct mcp_client_capabilities client_caps;
    unsigned long requests_handled;   /* 审计/诊断 */
};
```

V1 是单会话(stdio),但 `struct mcp_session` 已经做成**可实例化对象**而非散落全局,
V3 加 HTTP 时一个连接一个实例即可,协议层不需改动。

### 3.3 传输抽象(`mcp_transport.h`)

```c
struct mcp_transport {
    const char *name;                                        /* "stdio" */
    int (*send)(struct mcp_transport *t, json_object *msg);  /* 0 成功,-1 致命 */
    void (*close)(struct mcp_transport *t);
    void *priv;
};
```

薄抽象(两个函数指针)换来:协议层完全不感知 fd / socket,
V3 的 HTTP+SSE 只需新增一个实现文件。

### 3.4 工具注册表(`mcp_tools.h`)

11 个工具全部是**编译期静态表**(`const struct mcp_tool[]`,只读段):

```c
enum mcp_tool_class {           /* 供 ACL 引擎快速预判与文档归类 */
    MCP_TOOL_READ,              /* 只读              */
    MCP_TOOL_WRITE,             /* 可写              */
    MCP_TOOL_META,              /* 自省/元操作        */
};

struct mcp_tool {
    const char *name;
    const char *title;
    const char *description;
    const char *input_schema;   /* 静态 JSON 文本,rodata 段,零运行时解析 */
    enum mcp_tool_class class;
    struct mcp_annotations annotations;
    /* 返回 0 成功并把结果放进 *result(转移所有权);
     * 返回 -1 时若 *error 非 NULL 则作为 JSON-RPC error.data */
    int (*handler)(struct mcp_session *s, json_object *args,
                   json_object **result, json_object **error);
};
```

**为什么 schema 存静态字符串而不是启动时解析成 `json_object`?**
11 个工具的 schema 加起来约 3~4 KB 文本;解析成 json-c 对象树后常驻内存会膨胀数倍
(每个 key/value 都是独立分配)。嵌入式设备上,**用 CPU 换内存**是正确的交易:
`tools/list` 是低频调用(客户端一般只调一次),届时按需解析即可。
解析结果做一次性缓存(首次 `tools/list` 后驻留),hints 换代时失效。

### 3.5 Hints 表(`hints_loader.h`)

```c
struct mcp_annotations {
    bool valid;              /* hints 未提供时为 false,输出时省略 */
    bool read_only_hint;
    bool destructive_hint;
    bool idempotent_hint;
    bool open_world_hint;
};

struct mcp_hint_method {
    char *name;
    char *summary;
    bool has_readonly;       /* "readonly" 字段是否存在 */
    bool readonly;
    struct mcp_annotations ann;
    struct mcp_hint_method *next;
};

struct mcp_hint_object {
    char *object;            /* ubus 对象精确名,如 network.interface.wan */
    char *summary;
    enum mcp_hint_source { MCP_HINT_SRC_CORE = 0, MCP_HINT_SRC_AUTO } source;
    struct mcp_hint_method *methods;
    char *src_path;          /* 来源文件,重载诊断用 */
    struct mcp_hint_object *next;
};

struct mcp_hint_table {
    struct mcp_hint_object *head;
    unsigned int objects;
    unsigned int methods;
    unsigned int generation;         /* 每次重载 +1,日志可追溯 */
};
```

**为什么单链表 + 线性查找?**
hints 规模是"几十个对象 × 每个几个方法",量级 10²。
一次 `ubus_call` 附带一次 hint 查找 = 最坏几百次 `strcmp`,约微秒级,
相对一次 ubus IPC 往返(数百微秒)完全可忽略。
而哈希表要多一份桶数组 + 冲突链内存。**线性扫描是这个规模下的最优解**,
且插入删除极简 —— 热重载时重建整表只需指针操作。

**原子换代**:读侧只拿一个指针:

```c
struct mcp_hint_table *hints_current(void);   /* 返回不可变快照 */
void hints_replace(struct mcp_hint_table *new_table);  /* 内部 __atomic_store_n */
```

重载流程:**构造全新表 → 原子换指针 → 释放旧表**。
因为 V1 是单线程事件循环(见 §4),不存在读者正在用旧表的情形,
释放是安全的;`__atomic` 仅用于把"单写者/多读者"的意图写进代码,
并为将来可能的线程化留一个正确起点。

### 3.6 ACL 规则表(`acl_engine.h`)

**优先级由数据结构固化,而不是靠函数里的 if 顺序** —— 这是安全底线。

```c
enum mcp_acl_layer {
    MCP_ACL_CORE_DENY = 0,   /* ① core 的任何 deny:最高,永不可覆盖 */
    MCP_ACL_CORE_CONFIRM,    /* ② core 的 confirm 规则:压过 auto allow */
    MCP_ACL_AUTO,            /* ③ auto 规则(用户已批准) */
    MCP_ACL_CORE_ALLOW,      /* ④ core 的普通 allow */
    MCP_ACL_LAYER_COUNT
};

enum mcp_access { MCP_ACCESS_DENY = 0, MCP_ACCESS_READ, MCP_ACCESS_WRITE };

struct mcp_acl_rule {
    char *object_pat;        /* 支持 glob:* 与 ? */
    char *method_pat;
    enum mcp_access access;
    bool confirm;
    char *rationale;         /* 人读的理由,同时进审计日志 */
    char *src_path;
    struct mcp_acl_rule *next;
};

struct mcp_acl_table {
    struct mcp_acl_rule *layers[MCP_ACL_LAYER_COUNT];
    unsigned int counts[MCP_ACL_LAYER_COUNT];
    unsigned int generation;
};

struct mcp_acl_decision {
    enum mcp_access access;
    bool confirm;
    enum mcp_acl_layer layer;          /* 命中层,审计用 */
    const struct mcp_acl_rule *rule;   /* 命中规则,审计用 */
};
```

判定算法:

```
mcp_acl_check(table, object, method, &decision):
    for layer in [CORE_DENY, CORE_CONFIRM, AUTO, CORE_ALLOW]:     # 顺序即优先级
        for rule in table->layers[layer]:
            if glob(rule->object_pat, object) && glob(rule->method_pat, method):
                decision = {rule->access, rule->confirm, layer, rule}
                return HIT
    # 未命中任何规则 → 默认拒绝(最小权限)
    decision = {MCP_ACCESS_DENY, false, 无, NULL}
    return DEFAULT_DENY
```

**默认拒绝**是这里最重要的安全属性:漏写一条 ACL 的后果是"AI 用不了",
而不是"AI 拿到了未授权能力"。新增工具/新增 ubus 对象都不会自动开洞。

`is_deny_list` 字段区分规则来自 ACL 文件的 `rules[]` 还是 `deny[]`,
两者都进 `CORE_DENY` 层 —— 语义上都是"不可覆盖的禁止"。

### 3.7 重载状态(`mcp_reload.h`)

```c
struct mcp_reload_state {
    bool hints_dirty;
    bool acl_dirty;
    unsigned int requested_gen;      /* 合并同一轮事件循环内的多次触发 */
    int inotify_fd;                  /* -1 表示不可用,已降级 */
    int watch_hints_core, watch_hints_auto, watch_acl_core, watch_acl_auto;
    bool poll_fallback;              /* inotify 不可用时的轮询兜底 */
    struct uloop_timeout debounce;   /* 编辑一次写多个事件,去抖 */
    struct uloop_timeout poll;
};
```

**去抖是必须的**:用 `vi` 改一个文件会触发 `IN_CREATE`+`IN_MODIFY`+`IN_MOVED_TO` 等
多个事件;不做去抖会造成同一秒内重载 3~5 次,白烧 CPU 与内存。

---

## 4. 并发模型:单线程 uloop 事件循环

**决策:V1 不用线程,不用锁。**

`mcpd` 把四类事件源统一挂到 libubox 的 `uloop`(epoll):

| 事件源 | 挂载方式 | 回调职责 |
| :--- | :--- | :--- |
| stdin 可读 | `uloop_fd_add(&f_stdin, ULOOP_READ)` | 读入字节流,按 `\n` 切分完整行,逐行处理 |
| inotify fd | `uloop_fd_add(&f_inotify, ULOOP_READ)` | 排空事件,置脏标记,启动去抖定时器 |
| ubus 连接 | `ubus_add_uloop(ctx)` | ubus 响应/事件 |
| SIGHUP/HUP | `uloop_signal_add(&s, SIG_HUP)` | 强制全量重载 |

理由:

1. **与 OpenWrt 基础系统同构**。`ubusd`、`rpcd`、`netifd` 全是 uloop 单线程事件循环。
   `mcpd` 注册 ubus 对象、还要走 ubus 客户端,**本来就必须跑 uloop** ——
   引入线程等于把同一套 fd 处理拆成两半,徒增竞态。
2. **消灭锁**。ACL/hints 快照换代、会话状态机、stdio 缓冲全部单线程访问,
   不需要互斥量,也就没有死锁与锁序问题。对 < 2 MB 内存目标也友好。
3. **MCP 是请求-响应语义**。V1 无服务端主动推送(notifications 仅在写入类操作后发,
   且可在同一回调内完成),不需要并发处理能力。

代价与边界:**任何一次工具调用都会阻塞整个事件循环**。
因此 ubus 调用必须带**超时**(`ubus_invoke` 的 `timeout` 参数,默认 5 s),
不允许出现无限等待。这是设计约束,写进代码注释。

---

## 5. "绝不污染 stdout"的结构性保证

不是靠"记得别 printf"这种纪律,而是让污染在物理上不可能:

```
启动(stdio 模式):
    g_rpc_out_fd = dup(STDOUT_FILENO);      /* 保留真正的 JSON-RPC 通道 */
    dup2(STDERR_FILENO, STDOUT_FILENO);     /* 此后 fd 1 就是 stderr     */
```

之后:

* 任何 `printf` / `puts` / `fwrite(stdout)` / 第三方库(如 json-c 的调试输出)
  写 fd 1,实际都进 stderr,**不会破坏 JSON-RPC 流**;
* JSON-RPC 只经 `g_rpc_out_fd` 写出。

日志本身走 libubox 的 `ulog`(已核实其 `ULOG_STDIO` 通道写 `stderr` 而非 stdout),
但**仍保留上述重定向**,因为"当前依赖恰好不写 stdout"不是可依赖的不变量。

---

## 6. 数据流(一次 `tools/call` 的完整路径)

```
stdin ──read──▶ mcpd.c 行缓冲
                   │ 一行完整 JSON
                   ▼
            jsonrpc_parse()                 ← L2:纯信封解析,失败即回 -32700
                   │ struct jsonrpc_msg
                   ▼
            mcp_protocol_dispatch()         ← L3:状态机校验(必须先 initialize)
                   │ method == "tools/call"
                   ▼
            mcp_tools_call()
                   │ ① 查表定位工具(未知名 → -32602)
                   │ ② 参数校验(schema 必填项)
                   │ ③ **问 ACL**:acl_check(object, method)
                   │       ├─ DENY  → 返回授权拒绝(附 rationale,不泄露策略细节)
                   │       ├─ READ/WRITE + confirm → 需确认流程
                   │       └─ 放行
                   ▼
            ubus_bridge_call() / uci_bridge_*()   ← L1:libubus / libuci
                   │ 结果 JSON 文本
                   ▼
            jsonrpc_response_new()          ← L2:封回信封
                   ▼
            transport->send()  ──write(g_rpc_out_fd)──▶ stdout(单行)
```

Hints **不在此路径上参与判定**,只在两个地方被读:
`tools/list` 的 `description` 叠加,以及 `ubus_describe` 的结果标注。
这条边界是安全模型的核心:**hints 影响 AI 的理解,ACL 决定 AI 的权力**。

---

## 7. 与需求书的偏差说明

| 需求书原文 | 实际设计 | 依据 |
| :--- | :--- | :--- |
| "静态链接,二进制必须能在无额外依赖的 OpenWrt 系统上运行" | **动态链接** `libubus`/`libuci`;`libubox`/`libjson-c` 有 `.a` 可选静态 | 官方 `package/system/ubus/Makefile` 的 `Package/libubus/install` 只装 `libubus.so.*`;`package/system/uci/Makefile` 的 `Build/InstallDev` 只提供 `libuci.so*` + `libucimap.a`。**staging 中不存在 `libubus.a` / `libuci.a`**(已在 build-host 实测确认)。且需求书的 `ubus call mcpd reload` 要求注册 ubus 对象,必须链接 libubus —— 排除了 CLI+popen 的纯静态方案 |
| 工具后端标注为 `ubus list` 等 CLI 命令 | 用 **libubus C API** 直接调用 | 已为 `mcpd reload` 引入 libubus 依赖;再 fork CLI 只会增加峰值内存(嵌入式最敏感指标)与输出二次解析成本。blobmsg 类型信息也能原样保留 |
| `uci_apply` "复用 OpenWrt 机制" | V1 不实现;V2 用 `uci` 的 rollback 机制(参考 rpcd) | V1 范围只读,写路径需要 confirm 流程与回滚定时器,单独一期更稳 |
| 建议 `inotify`,并提到 fd 限制降级 | inotify 为主,**两级降级**:① 失效转定时轮询 ② SIGHUP 永远可用 | 需求书自身已指明该风险 |

第 1 条是对明确技术要求的偏离,**需要用户确认**;其余为等价或更优实现。

---

## 8. 实现进度

### 8.1 已完成,且已在开发机上验证

验证手段是三层,缺一不可:`make test`(单元测试)、`make e2e`(真实进程 + 真实管道
驱动的 stdio 端到端)、以及 `-fsanitize=address,undefined` 下的同一套测试。

| 模块 | 状态 | 验证 |
| :--- | :--- | :--- |
| `mcp_log.c` | 完成 | 随全部测试链接运行 |
| `mcp_util.c` | 完成 | glob 匹配 18 项断言,含 `?`/`*`/空串边界 |
| `jsonrpc.c` | 完成 | 78 项断言:id 保类型、单行序列化、9 类错误分类、一行两条消息拒绝 |
| `acl_engine.c` | 完成 | 分层优先级 5 组断言:core deny 最高、core confirm 压 auto allow、auto allow 压 core allow、默认拒绝、无表也拒绝 |
| `mcp_tools.c` | 完成 | 5 个 V1 只读工具 + ACL 门禁 + MCP 结果信封 |
| `mcp_protocol.c` | 完成 | 握手、版本协商、状态机、方法分发、schema 驱动参数校验、resources/prompts |
| `mcp_transport.c` | 完成 | stdio 行分帧、CRLF 容错、超长行丢弃、**stdout 结构性保护** |
| 单元测试 | 完成 | 3 个测试程序 |
| stdio e2e | 完成 | 30 项断言,真实子进程 + 真实管道 |

`-fsanitize=address,undefined` 全绿,无泄漏、无越界、无未定义行为。

实测确认的两条 json-c 事实(都已写进代码注释,避免后人重踩):

1. `json_object_new_null()` **返回 NULL**,且 `json_object_object_get_ex()` 对
   `"id":null` 返回 true 但 value 为 NULL —— 所以"无 id 成员"与"id 为 null"
   只能靠 `has_id_member` 区分,不能用 `id != NULL`。
2. `json_object_object_add()` **偷取**引用(不增加引用计数),而
   `json_object_to_json_string_ext()` 返回的是**对象内部缓冲**,不可 `free()`。

### 8.2 尚未完成

| 项 | 说明 |
| :--- | :--- |
| `mcpd.c` 生产入口 | uloop 事件循环、stdin fd、inotify fd、SIGHUP、`ubus call mcpd reload` 注册 |
| `ubus_bridge.c` / `uci_bridge.c` | 目前开发机用 `tests/stubs` 替身;真实 libubus/libuci 实现待写 |
| `hints_loader.c` + 热重载 | hints 语义叠加与 inotify 换代 |
| `mcp-hints-core` 包与示例 hints/ACL | 数据包与 `config` 菜单 |
| OpenWrt 包 Makefile | `PKG_*` 规范、`Build/Prepare` 内嵌源码 |
| README、交叉编译、LXC 实测 | 交付物 5 与验证底座 |

### 8.3 与本文档 §1 目录规划的差异

`mcp_resources.c` 与 `mcp_prompts.c` **没有拆成独立文件**,而是作为静态函数内联在
`mcp_protocol.c` 里。原因:V1 的资源只有 2 个、提示只有 3 个,各自约 60 行,
拆文件带来的头文件与 include 维护成本超过了收益 —— 与"小、可组合"的判断一致。
等 V2 引入写资源与动态提示后再拆。

### 8.4 边界声明

**开发机上的绿色结果不能证明 ubus/uci 可用。** 那些路径跑的是 `tests/stubs` 里的
固定替身,它们只用于断言协议行为。后端的真实性只能在 host LXC 的 OpenWrt 上验证,
这是 DESIGN 第八节的唯一验收标准,不接受替身通过作为替代证据。


---

## 9. Round 2 实现与验证记录

### 9.1 本轮新增

| 模块 | 说明 |
| :--- | :--- |
| `hints_loader.c` | hints 加载、core→auto 合并(按对象、按方法);**对象名支持 glob**,精确优先 |
| `mcp_reload.c` | inotify 监听 + 200 ms 去抖 + SIGHUP + 轮询兜底(指纹比对) |
| `ubus_bridge.c` | 真实 libubus:list / describe / call(带 5 s 超时)+ 注册 `mcpd reload` |
| `uci_bridge.c` | 真实 libuci:get / show(含匿名节 `@type[N]` 编号)/ set / commit |
| `mcpd.c` | 生产入口:uloop + stdin fd + ubus + 热重载 + SIGHUP/SIGTERM |
| `mcpd/Makefile` | OpenWrt 包,源码内嵌,`postinst`/`prerm` 触发热重载 |
| `mcp-hints-core/Makefile` | BusyBox 式 `config` 菜单;**ACL 安全底线不受菜单控制** |
| `mcp-hints-core/files/` | 4 个示例 hints + 4 个示例 ACL |

### 9.2 一处设计澄清

原先文档说 hints 叠加在 `tools/list` 的工具描述上,**这是错的**。hints 描述的是
ubus **对象与方法**,因此改为叠加在 `ubus_list` 与 `ubus_describe` 的**结果**上:
- `ubus_list` 保持 `objects` 为纯字符串数组,摘要走旁路 `hints` 映射(无标注时该字段不出现)
- `ubus_describe` 的原始签名与 `hint` 注解分开放,一眼可辨哪个是"能调什么"、哪个是"意味着什么"

### 9.3 交叉编译验证(build-host, x86_64/musl)

```
$ x86_64-openwrt-linux-gcc -std=gnu99 -O2 -static-libgcc ... *.c
CROSS-COMPILE OK
```

- 产物 **64 480 字节**(stripped),远低于 500 KB 目标
- 运行时依赖仅:`libubus`、`libblobmsg_json`、`libubox`、`libuci`、`libjson-c`、`libc`
  —— 全部属于 OpenWrt 基础系统,符合替换后的不变量
- 加 `-static-libgcc` 消除了 `libgcc_s.so.1` 依赖(纯 C 程序不需要共享 unwind 运行时,
  少一个 .so 就少一个在精简镜像上缺失的可能)

### 9.4 真实二进制 stdio 端到端

用 musl loader 直接运行交叉编译产物,经管道喂入 MCP 消息:

| 检查 | 结果 |
| :--- | :--- |
| `initialize` | `2025-06-18` / `mcpd` / capabilities: prompts, resources, tools |
| `tools/list` | 5 个工具:ubus_call, ubus_describe, ubus_list, uci_get, uci_show |
| `tools/call ubus_list`(无 ACL 文件) | `isError: true`,`operation refused by policy` |
| **stdout 纯净度** | **全部 3 条输出均为合法 JSON-RPC,零污染**;日志全部在 stderr |
| ACL 默认拒绝 | 0 条规则 → 拒绝,日志:`no matching rule -> default deny` |
| 退出 | stdin 关闭后优雅退出 |

这证明从 stdio → uloop → 协议层 → 工具层 → ACL → bridge 的完整链路,在**真实交叉
编译产物**上成立(后端因容器内无 ubusd 而走到错误路径,这本身也验证了 ACL 与错误处理)。

**过程中发现**:`< file` 重定向会让 stdin 成为普通文件,而 epoll 不支持普通文件,
`uloop_fd_add` 因而失败。真实 MCP 客户端总是用管道,故此非缺陷,但错误信息已改为
明说这一点(并写进注释,替下一个人省下重新发现的时间)。

### 9.5 仍未完成

- **host LXC 的 OpenWrt 实测** —— 这是唯一能验证真实 ubus/uci 后端的验收标准,尚未执行
- V2 写路径工具(`uci_set`/`commit`/`apply`/`confirm` 的 MCP 工具层封装)
- meta 工具 `mcp_propose_hint` / `mcp_propose_acl`
- V3 HTTP/SSE 传输

---

## 10. Round 3:真实设备验收(host LXC + OpenWrt)

### 10.1 验证底座

从 build-host 取用**现有 .config 编译出的 OpenWrt rootfs**
(`openwrt-x86-64-generic-rootfs.tar.gz`,203 MB,sha256 校验一致),
在 host 上建 LXC 容器(VMID <vmid>,256 MB / 2 核,接 vmbr1 避免与真实网关冲突)。

容器内 `/etc/config/network` 不在 rootfs 里(OpenWrt 首次启动时生成),
为避免把默认的 192.0.2.1 配到测试网桥上,预先放入了一个明确的最小配置
(loopback + `lan proto none`)。这是**为测试环境做的适配**,其余均为原样。

运行时状态:procd(PID 1)、ubusd、rpcd、netifd 正常,`ubus list` 返回 **57 个对象**
(含 hostapd / dhcp / dnsmasq / iwinfo,正好对应随包发布的 hints)。

### 10.2 验收结果

| 项目 | 结果 |
| :--- | :--- |
| 交叉编译产物部署运行 | 64 480 字节,容器内直接运行 |
| ubus 连接 | `connected to ubusd` |
| 自注册 | `registered ubus object "mcpd" with method "reload"` |
| ACL 加载 | 34 条规则:core-deny 19 / core-confirm 1 / core-allow 14 |
| hints 加载 | 4 个对象、10 个方法;`network.interface.*` 的 glob 匹配到真实接口名 |
| inotify | `hints/core=1 hints/auto=2 acl/core=3 acl/auto=4` —— 四个目录全部就位 |
| **stdio e2e** | **37/37 通过**(真实 ubus/uci 后端) |
| **热重载** | **5/5 通过** —— 运行时注入 deny 规则后 `uci_get` 立即被拒,移除后立即恢复,**全程未重启 mcpd** |
| `ubus call mcpd reload` | 成功 |

### 10.3 三个只有真机能暴露的问题

1. **对象名冲突被误报为神秘错误**。`ubus_add_object` 在路径已注册时返回
   "Invalid argument"(ubusd 的 `avl_insert` 失败),不提示原因。实测中它由**上一个
   未干净退出的 mcpd 实例**造成。已改为注册前先 `ubus_lookup_id` 探测并给出
   可操作的诊断(见 `ubus_bridge.c`)。
2. **组合短选项 `-vf` 不被接受**。POSIX 习惯写法被顶回,白白耗掉一轮排查。已支持。
3. **stub 与真实 bridge 的字段名漂移**。真实 `ubus_describe` 返回 `signature`,
   而 stub 返回 `methods` —— 本地 e2e 因此无法发现该差异。已让 stub 对齐真实实现,
   并把 e2e 断言写成**面向实际存在的 ubus 对象**(而非写死 fixture 名字),使同一套
   断言在开发机与真机上都成立。

### 10.4 测试方法论教训

热重载验证的第一版**报了假阳性失败**:它用 `pct exec ... sh -c "printf > file"`
注入 ACL,写入静默失败,于是"注入"和"移除"两步都成了空操作,测试却指责热重载坏了。
改为 `pct push` 传输 + **回读校验**后立刻 5/5 通过。

**测试必须能区分"什么都没发生"与"功能坏了"**,否则它比没有测试更糟 —— 它会让你
去修一个不存在的问题。

---

## 11. Round 4(P0):让真正的 OpenWrt 构建系统处理这两个包

### 11.1 为什么这一步不能省

在此之前,所有"交叉编译成功"的结论都来自**裸交叉 gcc 直接编译 `mcpd/src/*.c`**。
那条路径绕过了 `Build/Prepare`、`PKG_*` 变量、`config` 菜单、`install` 段与
`postinst`/`prerm` —— 也就是说,**整条部署链从未被执行过**。

### 11.2 抓到的真实缺陷

`mcp-hints-core` 构建失败:

```
make[3]: *** No targets specified and no makefile found.  Stop.
ERROR: package/feeds/shellmcp/mcp-hints-core failed to build.
```

**根因**:纯数据包没有源码,而 OpenWrt **默认**的 `Build/Compile` 会在空的
`$(PKG_BUILD_DIR)` 里执行 `make`。必须显式覆盖:

```makefile
define Build/Compile
	true
endef
```

**这个缺陷在裸交叉 gcc 构建下不可能被发现** —— 它证明了 P0 的价值:
"代码能编译"与"包能构建"是两件不同的事。

### 11.3 验证结果

| 检查 | 结果 |
| :--- | :--- |
| `src-link` feed 挂载 | 扫描识别两个包;`Collecting package info: ... done` |
| BusyBox 式次级菜单 | `tmp/.config-package.in` 中生成完整 `menu "MCP core hints"` |
| `mcpd` 构建 | ✅ `mcpd-0.1.0-r1.apk`(25 294 B,全量 5.7 s) |
| `mcp-hints-core` 构建 | ✅ `mcp-hints-core-0.1.0-r1.apk`(3 788 B) |
| 依赖解析 | `libc libubox libubus libuci libjson-c libblobmsg-json`;hints 包依赖 `libc mcpd` |
| `postinst`/`prerm` | 正确嵌入 apk 的 `post-install`/`pre-deinstall`,含 `ubus call mcpd reload` |
| **菜单控制内容** | 关闭 `MCP_HINTS_WIRELESS` 重编后 `wireless.json` 从 payload 消失,**而 4 个 ACL 文件仍在** |

最后一行是本节最重要的证据:它同时证明了菜单**不是装饰**,以及
**ACL 安全底线确实不受菜单控制**这一设计意图成立。

### 11.4 一个环境事实(影响 README)

目标版本的 OpenWrt 用 **apk**,不是 opkg —— 产出 `.apk` 而非 `.ipk`。
README 的部署命令已相应更正。

### 11.5 对用户构建环境的处理

改动仅限:在 `feeds.conf` 追加一行 `src-link shellmcp`(保留,便于后续迭代)。
`.config` 的临时改动**已完整还原**;备份留在
`~/openwrt/{.config,feeds.conf}.bak-mcpd`。

---

## 12. Round 5(P1):用官方 MCP SDK 做互操作验证

### 12.1 为什么需要"别人的客户端"

此前所有客户端(单元测试、stdio e2e、热重载验证)都是我们自己写的 Python 脚本。
它们能证明 mcpd 与**我们自己**对规范的理解一致,但证明不了第三方实现是否接受
我们的消息分帧、握手与工具结果。

`@modelcontextprotocol/client` 是其它 AI 客户端所依赖的官方 TypeScript SDK
(DSH 的 `dsh-mcp-client` 正是把它的能力桥接到 `ctx.tools`)。
`tests/e2e/sdk_client_verify.mjs` 直接驱动它,因此这次通过含金量不同。

### 12.2 抓到的真实缺陷:stdin EOF 时 mcpd 不退出

接入真实客户端前先问了一个问题:**客户端关闭 stdin 时,mcpd 会不会自己退出?**
不会 —— 它会在 uloop 里永远空转,每次会话都在设备上留下一个孤儿进程。

**根因**(libubox `uloop-epoll.c`):

```c
if (events[n].events & (EPOLLERR|EPOLLHUP)) {
        u->error = true;
        if (!(u->flags & ULOOP_ERROR_CB))
                uloop_fd_delete(u);      /* 删 fd,不调用回调 */
}
```

客户端关闭 stdin 产生的正是 **EPOLLHUP**。没有 `ULOOP_ERROR_CB` 时 libubox
**删掉 fd 且永不回调**,于是 `stdin_cb` 里 `read()==0 → uloop_end()` 那条路径
根本执行不到。

**为什么三个测试全都没抓到**:
- 开发机 host 版用阻塞 `read` 循环,不走 uloop → 天然正确;
- 单元测试不碰 uloop;
- 真机 e2e 的 `close()` 会 `kill` 进程兜底,把症状掩盖了。

**修复**:`uloop_fd_add(..., ULOOP_READ | ULOOP_ERROR_CB)`(stdin 与 inotify 两处)。
inotify 同样加上,因为一个被静默删除的 watch fd 会让热重载无声失效 ——
对一个卖点就是"改完自动生效"的功能来说,那是最糟的失败方式。

修复后:容器内 `printf ... | mcpd -f` **1 秒干净退出**(此前挂到 120 s 超时),
日志出现 `stdin closed by the client; exiting`,且容器内无孤儿残留。

### 12.3 验证结果

| 模式 | 结果 |
| :--- | :--- |
| `make sdk-verify`(开发机,替身后端) | **23/23** |
| `make sdk-verify-device`(真实 OpenWrt) | **25/25** |

真机模式的关键断言:官方 SDK 通过 ssh→LXC 驱动 mcpd,`ubus_list` 看到
**58 个真实 ubus 对象**,`uci_get network.lan.proto` 读到真实值 `none`,
hints 旁路映射随附,ACL 拒绝以 `isError` 而非成功返回,资源与提示均可用。

### 12.4 一个协议演进信号

官方 SDK 请求的协议版本是 **`2025-11-25`**,而 mcpd 支持到 `2025-06-18`,
于是回退(日志:`client asked for protocol 2025-11-25, answering 2025-06-18`)
——SDK **接受了**回退,版本协商逻辑因此被外部实现验证。

这不是缺陷(需求书只要求 2024-11-05 及以上),但它是一个明确的提示:
协议已有更新版本在实际使用。是否需要跟进,应作为独立决策,而不是顺手改版本号 ——
新版本可能带来行为差异,需要在真机上重新验证。

---

## 13. Round 6:部署到真实路由器(test-vm),以及跨库 ABI 版本的构建

> **更正(详见 §24)**:本节及 §18/§19/§22 中写成「test-vm,`ssh test-vm`,
> 192.0.2.1」的主机实际上是 **router 主路由**(`router.example.invalid:19722`)。
> 真正的 test-vm 是 **192.0.2.10**(同样 SSH 端口 19722、同一把密钥),
> 两者库 ABI 恰好相同(`libubox.so.20260523`),所以同一份二进制都能跑。

### 13.1 遇到的真实障碍

test-vm(host 上的 QEMU,`ssh test-vm`,192.0.2.1)跑的是
**OpenWrt SNAPSHOT r35062-a1ab701efa**,而 build-host 的构建树是更新的 revision。
结果:同一个 `mcpd` 在两个环境上要求的 **soname 不同**,而 soname 是硬绑定。

| 库 | test-vm 实际 | 当前构建树产出 |
| :--- | :--- | :--- |
| libubox | `libubox.so.20260523` | `libubox.so.20260708` |
| libubus | `libubus.so.20260523` | `libubus.so.20260628` |
| libblobmsg_json | `libblobmsg_json.so.20260523` | `*.so.20260708` |
| libuci | `libuci.so.20250120` | **一致** |
| libjson-c | `libjson-c.so.5` | **一致** |

直接 `apk add` 会因依赖不满足被拒;强拷二进制也加载不起来(找不到 `.so`)。
**升级 test-vm 上的库不是选项** —— libubox 的 ABI 版本变了,单方面升级会破坏
设备上所有依赖它的既有二进制,那等于升级整个系统。

### 13.2 解决路径(局部、安全、不动对方环境)

只为目标 ABI 编译 **libubox** 与 **libubus** 两个库,再用它们的头文件重编 mcpd,
让 NEEDED 指向目标设备**本来就有的** soname —— 因此**不必往设备塞任何库**。

1. **libubox**:`dl/` 里恰好缓存了 `libubox-2026.05.23~1fe93d2f.tar.zst`,正是目标版本;
2. **ubus**:`dl/` 里没有目标 commit,从 `git.openwrt.org/project/ubus.git`
   checkout `795b32bb`(github 镜像当时 TLS 中断,feeds 同源的 git.openwrt.org 可用);
3. 两者都用**当前工具链**交叉编译 —— 纯 C 用户态库的 ABI 只取决于 libc,
   musl ABI 稳定,因此用新工具链编译旧源码是安全的;
4. uci 与 json-c 版本本就一致,无需处理。

踩到的两个坑:

- `staging_dir/host/bin/pkg-config` 是一个指向**不存在的** `/bin/pkg-config.real`
  的包装脚本,直接调用会失败。改用系统 `/usr/bin/pkg-config` +
  `PKG_CONFIG_{PATH,LIBDIR,SYSROOT_DIR}` 指向 staging 即可。
- 库的 soname 由 `-DABIVERSION=` 决定(OpenWrt 的包用**日期**当 ABI 版本,
  `abi_version_str(2026-05-23)` → `20260523`)。漏掉这个参数时 soname 退化成
  `libubox.so`,与目标设备对不上。

### 13.3 结果

```
NEEDED: libubus.so.20260523  libblobmsg_json.so.20260523  libubox.so.20260523
        libuci.so.20250120   libjson-c.so.5               libc.so
```

全部是 test-vm 上已有的库。部署只新增文件,不碰任何既有配置:

| 路径 | 内容 |
| :--- | :--- |
| `/usr/sbin/mcpd` | 二进制(64 480 B) |
| `/usr/share/mcp/{hints,acl}/{core,auto}/` | 4 个 hints + 4 个 ACL |

官方 MCP SDK 验证结果:**25/25 通过**,`ubus_list` 看到 **64 个真实对象**,
`ubus_describe` 返回 `network.interface.WireGuard` 的真实签名,
`uci_get network.lan.proto` 读到真实值 `static`,
ACL 拒绝以 `isError` 返回,关闭 stdin 后干净退出(无孤儿)。

卸载:`rm -f /usr/sbin/mcpd && rm -rf /usr/share/mcp`。

### 13.4 这说明什么(也不是什么)

**说明**:mcpd 能在**真实路由器固件**上运行,而不只是在专为它编译的测试底座上 ——
它依赖的只是 base system 本来就有的那五个库,这与需求书"不引入额外依赖"的目标一致。

**不说明**:本仓库的 **.apk 包**能装到 test-vm 上。包声明的依赖是新 ABI,
在旧固件上装不了。要让包可用,需要一份与目标固件匹配的 OpenWrt SDK 来构建
(`make package/.../compile` 那条路径),这正是本节手工流程所替代的东西。
这是**已知限制**,不是缺陷 —— 它源于 OpenWrt 的版本化 ABI 模型,任何包都一样。

---

## 14. Round 7:调研其它 OpenWrt MCP 项目,并修正 P2 方案

### 14.1 调研结果

| 项目 | 跑在哪 | 传输 | 授权模型 | 写操作确认 |
| :--- | :--- | :--- | :--- | :--- |
| [dbshadow/openwrt-mcp](https://github.com/dbshadow/openwrt-mcp)(Python) | **PC 上** | stdio MCP → 转 LuCI JSON-RPC over HTTP(还需往设备塞 `sys.lua`) | 设备登录密码 | **无**:`reboot()` 直接执行 |
| [morninglight-el/openwrt-mcp-server](https://github.com/morninglight-el/openwrt-mcp-server)(Rust) | 可在设备上,也可远程 | HTTP + MQTT(自称 "MCP-style",**不是标准 MCP**) | `x-api-token` + **命令白名单** + 风险元数据 | **无**:靠白名单排除危险命令 |
| [GlassOnTin/openwrt-mcp](https://pkg.go.dev/github.com/GlassOnTin/openwrt-mcp)(Go) | 设备外 | 未取到 | — | — |

三个共同点:**没有项目在设备上实现标准 MCP**;**没有一个使用 MCP elicitation**;
授权都更粗(密码 / token / 白名单),没有细粒度 ACL。

**所以它们没遇到我那个问题的原因是**:它们不做"允许但需确认",而是把危险操作
**直接排除**。我在 `confirm` 上想自己造一套机制,那是走偏了。

### 14.2 决定性发现:OpenWrt 自己就有这套机制

实测 rpcd 的 `uci` ubus 对象(test-vm):

```
"apply":{"rollback":"Boolean","timeout":"Integer"}
"confirm":{}   "rollback":{}   "revert":{"config"}   "changes":{"config"}
```

**无需 session 即可调用**(root 经 ubus),且写路径天然是两阶段的:

```
uci set（命名节,无 session）  → 成功
uci changes                   → {"changes":[["set","named","probe","2"]]}
commit 之前文件内容            → 仍是旧值(delta 只在内存)
uci revert                    → changes 清空
```

`uci apply {rollback:true, timeout:N}` + `uci confirm` 就是**人工确认 + 超时自动回滚**——
即需求书写的"复用 OpenWrt 机制"。它比 elicitation 更好:

* **不依赖客户端支持** elicitation(现实中 OpenWrt 场景几乎无人使用);
* **超时自动回滚是失效安全的**——没人确认时配置自己回到原状;
* 与 LuCI 同一后端,行为一致。

两个调用形态上的坑(已实测):

* `uci get {}`(空参数)**被拒绝**(Invalid argument),所以 `uci_show` 全集必须走
  `uci configs` 取列表再逐个 `get`;
* 匿名节必须用 `type` 寻址,不能用 `section`(否则报 "Not found",**不是**权限错误)。

### 14.3 方案修正(用户 2026-10-10 批准)

1. **放弃 elicitation**;上一版设计的"嵌套事件循环 / 异步状态机"两条路都不再需要。
2. **`uci_*` 全部改走 ubus 的 `uci` 对象**,不再直接链接 libuci。
   理由:`rpcd` 已把 uci 完整暴露在 ubus 上,而现有的 `uci_bridge.c` 是重复造轮子,
   而且**缺** changes / revert / rollback。改走 ubus 后代码更少、去掉 libuci 依赖、
   自动获得这些能力,并完全统一在 ubus 一层——这才是"把 MCP 做成 ubus 的通用壳程序"。
3. **写路径安全模型 = ACL(能改什么)+ OpenWrt rollback timer(改错自动回滚)**,
   两者都是现成的,不需要新造。
4. **代价**:`uci_*` 从此依赖 rpcd 运行(标准 OpenWrt 默认如此,LuCI 也依赖它)。

---

## 15. Round 8:P2 实现 —— uci 走 ubus,写路径打通

### 15.1 做了什么

| 项 | 结果 |
| :--- | :--- |
| `uci_bridge.c` 重写 | 全部改走 rpcd 的 `uci` ubus 对象;**libuci 依赖消失**(NEEDED 里已无 `libuci.so`) |
| 新增能力 | `changes` / `revert` / **`apply {rollback,timeout}`** / `confirm` |
| 工具数 | 6 → **11**:新增 `uci_set` / `uci_commit` / `uci_apply` / `uci_confirm` / `uci_revert` |
| `uci_apply` 的安全默认 | **`rollback=true`、timeout 默认 30 s、上限 600 s** |
| 示例 ACL | `50-uci-write.json` **不授予任何权限**,只写明如何逐条开启 |
| 包依赖 | `-libuci` 改为 `+rpcd` |

### 15.2 实测:什么验证了,什么没有

**已验证(容器 <vmid>,真实 rpcd)**

```
uci_set   → {"key":"mcptest.named.probe","value":"2","staged":true}
uci_commit→ {"committed":"mcptest"}
磁盘文件   → probe '2'          ← 写路径确实落到盘上
```

**发现并修掉的问题**:`apply` **必须是会话绑定**的。
不带 `ubus_rpc_session` 时 rpcd 回 **"Invalid argument"**;带上之后请求被接受。
与 `get/set/commit` 不同 —— 因为回滚必须绑定到某个能比这次调用活得更久的东西。
已实现:apply 前用 `session create` 取一个会话,跨 apply→confirm 持有,confirm 后销毁。

**尚未验证:`apply` 的自动回滚**

容器里 apply 返回 **"No response"**(rpcd 不回复——用 `ubus call uci apply` 直接跑也一样,
所以不是 mcpd 的问题),而等待 16 s 后配置**没有**回滚。

最可能的原因:apply 会触发 `reload_config` / 服务重载,而容器里的 `mcptest` **不是真实服务**,
reload 失败导致 rpcd 没有把回滚定时器建立起来。也就是说,**这条路径在容器里没有可验证的
条件**,需要在有真实服务的设备上验证。

**因此 `uci_apply` 的失效安全属性目前只有代码与设计依据,没有实测证据。**
这一点必须如实标注,不能因为 "set/commit 通了" 就默认 apply 也通。

### 15.3 另一处需要处理的行为

`apply` 返回 "No response" 时,当前实现把它当作**失败**(`isError: true`),
但那个时刻变更**可能已经生效**。这会造成"报告失败、实际成功"的误导。
处理方式需要决定:是把它视为"已发出、结果未确认"的独立状态,还是先弄清
rpcd 为何不回复再定。**在此之前不应把 apply 说成可用。**

---

## 16. rpcd 的回滚为什么没生效:根因与修正方向

### 16.1 实测复现

容器 <vmid>,用**真实服务**的配置(`dhcp.lan`,apply 会真的 reload dnsmasq):

```
baseline                    100
经过 mcpd: set → commit → apply {rollback:true, timeout:12}
  rpcd 日志                 dnsmasq 确实被 reload 了(apply 真的执行了)
  但日志里没有任何回滚记录
  apply 返回                "No response"
12 秒后、25 秒后(会话保持存活) 仍然是 150   ← 没有回滚
```

### 16.2 根因(rpcd 的 `uci.c`)

```c
if (!tb[RPC_T_SESSION])  return UBUS_STATUS_INVALID_ARGUMENT;   /* 必须带会话 */
snprintf(tmp, ..., RPC_UCI_SAVEDIR_PREFIX "%s/*", sid);
if (glob(tmp, GLOB_PERIOD, NULL, &gl) < 0) return UBUS_STATUS_NOT_FOUND;
ret = rpc_uci_apply_access(sid, &gl);                            /* 会话要有 apply 权限 */
...
if (rollback) { strncpy(apply_sid, sid, RPC_SID_LEN); /* 之后才起 apply_timer */ }
```

rpcd 的 `apply_timer` **确实存在**(`static struct uloop_timeout apply_timer`),但它有一条
严格的进入条件链:

1. 必须提供 `ubus_rpc_session`;
2. 该会话的 **savedir 里必须已经有 delta**(这就是 LuCI 的工作流:`uci set` 把改动写进
   **本会话**的 savedir,`apply` 再从那里取备份);
3. 该会话必须**有 `uci apply` 的 ACL 权限**。

mcpd 用 `session create` 建的**空会话**三条都不满足:savedir 是空的、没有任何 ACL 授权。
所以定时器从未建立 —— 这解释了"dnsmasq 被 reload 了,但什么都没回滚"。

**也就是说:rpcd 的回滚不是给任意 ubus 调用者用的通用能力,而是 LuCI 会话工作流的一部分。**
要复用它,mcpd 就得完整模仿 LuCI:同一个会话贯穿 set→apply→confirm、delta 写进该会话的
savedir、并且设法让该会话拿到 `uci apply` 权限(而空会话拿不到,登录又需要密码)。

### 16.3 修正方向:mcpd 自己实现回滚

需求书写的是"集成 OpenWrt 的 rollback timer(**参考** rpcd 的 `uci apply` 实现)"。
参考它的语义(先快照、再应用、超时则恢复),由 mcpd 自己实现,比模仿 LuCI 的会话工作流更简单、
且不需要任何会话权限:

| 步骤 | 做法 |
| :--- | :--- |
| apply | 把 `/etc/config/` 快照到私有目录 → `uci commit` → 调 rpcd 的 `reload_config` |
| 计时 | libubox 的 `uloop_timeout`(**不需要**事件循环重入 —— 这正是当初担心的那件事,现在证明它根本不必要) |
| 超时 | 恢复快照 → `reload_config` |
| confirm | 取消定时器、删除快照 |

**注意**:`reload_config` 是 rpcd uci 对象里的无参方法(`"reload_config":{}`),不需要会话,
因此这条路径上唯一需要会话的 `apply` 被绕开了。

### 16.4 当前状态(必须如实标注)

- `uci_set` / `uci_commit` / `uci_revert`:**已实测可用**(写路径确实落到盘上);
- `uci_apply` / `uci_confirm`:**当前实现不可用** —— 它依赖的 rpcd 回滚在本架构下建立不起来;
  在按 §16.3 重做之前,**不得对外宣称写路径可用**,也不应把这两个工具算作已交付。

---

## 17. P2 完成:自带回滚,三条路径全部实测

### 17.1 实现

`uci_apply` 不再使用 rpcd 的 apply/会话机制(见 §16),改为:

| 步骤 | 做法 |
| :--- | :--- |
| **快照** | 在**第一次写操作之前**(`uci_set` 时,幂等)把 `/etc/config` 复制进 tmpfs |
| **应用** | rpcd 的 `reload_config` —— 无参、不需要会话 |
| **计时** | libubox 的 `uloop_timeout` |
| **超时/退出** | 恢复快照 → `reload_config` |
| **确认** | 取消定时器、删除快照 |

### 17.2 过程中修正的两个真实缺陷

1. **回滚窗口随进程消失**。`uloop_timeout` 活在 mcpd 进程里,而 MCP 客户端用完就关管道,
   mcpd 随之退出 —— 于是"没人确认"变成"变更悄悄永久生效",恰好是 `uci_apply` 承诺的反面。
   修正:退出时若有未确认的窗口,**立即回滚**。

2. **快照取晚了**。第一版在 `apply` 时快照,而那时 `commit` 早已把新值写盘,
   所谓"恢复前一版配置"恢复的正是它本该撤销的那次变更 —— 而且它**报告成功**。
   修正:快照前移到**第一次写入之前**(`uci_set`),`apply` 只负责启动定时器。
   一个静默地恢复成"改动后"状态的回滚,比没有回滚更糟。

### 17.3 实测结果(容器 <vmid>,真实服务 dnsmasq / `dhcp.lan.start`)

| 路径 | 结果 |
| :--- | :--- |
| **confirm** | `100 → set 150 → apply → confirm` → 最终 **150**,日志 `rollback cancelled` |
| **不 confirm 且客户端退出** | 最终 **100**,日志 `exiting with an unconfirmed configuration change; restoring...` |
| **不 confirm 且保持连接** | t=6 s 时 **150**;t=14 s(`uloop_timeout` 8 s 到期)读回 **100**,日志 `apply window expired without confirmation; restoring...` |

三条路径都得到期望结果,且快照在确认或回滚后都被清理。

### 17.4 一处设计收获

最初为写路径的"确认"设计的方案依次是:MCP elicitation → 嵌套事件循环 → 异步状态机 →
模仿 rpcd 的会话工作流 → **最后落在一个 `uloop_timeout` 上**。
前四个方案都在试图解决"在单线程事件循环里等待一个响应"这个**根本不存在的问题** ——
需要的从来不是"等待",而只是"到点被回调"。

---

## 18. test-vm 更新到 V2(12 工具),以及一次公网访问路径故障

### 18.1 结果

用当前源码(含 `mcp_rollback`、`mcp_propose_acl`)针对 test-vm 的旧 ABI 重新交叉编译并部署。
**官方 SDK 32/32 通过**,其中关键项:

| 项 | 结果 |
| :--- | :--- |
| 工具数 | **12**(`mcp_propose_hint`/`mcp_propose_acl` + 4 个 ubus + 6 个 uci) |
| `ubus_list` | 看到**真实 bus 上的 64 个对象** |
| `ubus_describe` | 返回 `network.interface.WireGuard` 的签名 |
| `uci_get` | 读到真实 `/etc/config` 值(`network.lan.proto = "static"`) |
| ACL | `system.reboot` 被拒并报为 `isError` |

部署内容:`/usr/sbin/mcpd`(84 992 B)+ `/usr/share/mcp/{hints,acl}/{core,auto,pending}`。
无需推送任何库——NEEDED 全部命中设备上已有的 soname(仍是 `libubox.so.20260523` 那一套)。

### 18.2 途中发现的公网访问路径故障(与 mcpd 无关)

更新开始时 `ssh test-vm` 突然不通,诊断结果是**两条公网路径同时失效,而设备本身健康**:

| 观察 | 结论 |
| :--- | :--- |
| `router.example.invalid` 只解析到 IPv6(`2001:db8:...`),本机 IPv6 无出口 | `Network is unreachable` |
| 强制 IPv4 得到 `203.0.113.7`,但 19722 连接超时 | 公网那条路(DDNS/端口转发)失效 |
| `qm status 101` = running、ping `192.0.2.1` 通、ARP 有条目、qemu 已运行 2 天 | **VM 与路由器本身正常** |
| `192.0.2.1:22` **Connection refused**,而 **19722 OPEN** | dropbear 本来就在 19722(用户自设),不是 22 |
| `http://192.0.2.1` → 302,80/443 均 OPEN | LuCI 与其它服务都正常 |

**所以问题是公网侧**(DDNS 记录或端口转发),不是设备。这一点值得运维知道——
它会让所有针对该路由器的远程操作在毫无征兆的情况下集体失效。

**绕过办法**(未改动任何配置):私钥在本机,而 LAN 只有 host 能到,于是用 `ProxyJump=host`
借道,即 `ssh -o ProxyJump=host -p 19722 -i ~/.ssh/id_ed25519 root@192.0.2.1`。
曾尝试把这个写法固化成一个 ssh 别名,但 `~/.ssh/config` 在当前沙箱下是只读的,故未落盘。

`sdk_client_verify.mjs` 因此新增 `MCPD_SSH_OPTS`(空格分隔的额外 ssh 选项),
否则这类"设备仅经局域网可达"的情形无法做 SDK 验证。


---

## 19. Round 9:插件工具通道(形态 A)与 test-vm 更新到 V2

### 19.1 需求与形态选择

用户提出一个前瞻性问题:有些插件自带 MCP,是否应保留通道让插件**自行注册自己的 MCP**,
并且 Agent 使用时应让**插件 MCP 优先于通用 MCP**。当时的结论(与用户确认):

| 形态 | 工具定义 | 执行 | 代价 |
| :--- | :--- | :--- | :--- |
| **A 声明式** | 插件写 JSON | mcpd | ACL 天然统一;无新进程 |
| **B 代理** | 插件自带 MCP server | 插件进程 | 表达力最强;但要 mcpd 当 MCP client、管子进程,且**执行权脱离 mcpd** |
| **C 只给 hints**(现状) | 无 | mcpd | 零成本;复杂工具表达不出来 |

**选 A,把 B 的口子留着**。理由:

1. **ACL 是唯一授权来源**。A 的工具由 mcpd 执行,天然经过 ACL;而 B 里工具是
   插件进程自己执行的,除非把 ACL 做进每次转发,否则这块安全模型就漏了。
2. 符合 OpenWrt 的**声明式/配置驱动**哲学——和现有 hints/ACL 目录是同一个模式。
3. 大多数插件的"好 API"就是一个 ubus 方法 + 一个 schema,A 能覆盖。

**「优先」必须是软优先**:命名空间(`<plugin>.<tool>`)加描述引导,而**不能**隐藏
通用工具——通用工具是兜底,藏起来会让一个坏掉的插件把路由器变成 AI 不可操作。
e2e 里有一条断言专门守这个(`generic ubus_call stays listed`)。

用户确认:**这是防御性设计**(还不知道哪个插件带 MCP,后续会对自己常用的插件
开发 MCP),同意先走 A 并留 B 的口子,同意声明位置
`/usr/share/mcp/plugins/<name>.json`,并要求把 test-vm 上旧的 V1 更新到 V2。

### 19.2 实现要点

- `plugins_loader.c/.h`:扫描 `*.json`,校验工具名(只允许 `[A-Za-z0-9_.-]`),
  解析 `name`(插件名)、每个工具的 `ubus.{object,method}`、`readonly`。
  **加载是纯数据**:文件里没有代码,加载它不会执行任何东西。
- **ACL 主体是插件身份**:`object = "plugin.<plugin>"`,`method = "<tool>"`。
  因此授一个工具不会顺带授该插件的其它工具;`readonly` 缺省为 **false**
  (即默认要 WRITE 级别),插件无法靠省略字段低估自己所需权限。
- `mcp_protocol.c`: `tools/list` 把插件工具追加在内置工具之后;`tools/call`
  在找不到内置工具时查插件表,走 `call_plugin_tool`(schema 校验 → ACL →
  `ubus_bridge_call`)。**声明本身不是授权**:没有对应 ACL 规则 = 默认拒绝。
- `mcpd.c`:`MCPD_PLUGINS_DIR`(默认 `/usr/share/mcp/plugins`),`config_reload`
  时加载并在指针层面原子换代,因此**装/卸一个插件包无需重启**(包的
  postinst 调 `ubus call mcpd reload` 即可)。
- 包安装:`mcpd/Makefile` 的 `install` 额外创建 `/usr/share/mcp/plugins` 空目录。

### 19.3 验证

| 层 | 结果 |
| :--- | :--- |
| `make test` | 4 套全绿 |
| `make e2e` | **64/64**(新增 7 条:插件工具列出、通用工具仍在、允许可调、无规则被拒) |
| SDK 本机 | 30/30 |
| SDK 设备(test-vm) | **30/30** |
| 设备插件探针 | **5/5**:`/usr/share/mcp/plugins/testdemo.json` → 调用真实 `system.info` |

设备探针路径:真实文件 → mcpd 加载 → tools/list 出现 `testdemo.info` →
ACL 放行 → 真 ubus `system.info` 返回系统信息 → 通用工具仍在列表中。探针文件
已从设备清理。

### 19.4 test-vm 重新部署到 V2

发现设备上 `mcpd` 是 **57 529 B 的 V1**(只有 4 个 ACL、无 pending 目录),
且系统已运行 4 天——像是重刷过固件。重新部署:

- 交叉编译(build-host,x86_64 musl,`-Os`,strip 后 **76 800 B**,sha256
  `79b1fc3eb5ca2e52dd6dc45d3a7a0be73bc9db2469006e212e1beae2f1921601`)
- 设备库与构建树**已对齐**(`libubox.so.20260721`、`libubus.so.20260925`、
  `libblobmsg_json.so.20260721`),70 天前那个"旧 ABI"问题不再存在,无需
  oldabi 前缀。
- 推送 6 个 ACL core 文件,补建 `acl/pending` 与 `plugins` 目录。
- 验证:hello→SDK 30/30;`uci_get` 读到真实值;ACL 拒绝为 `isError`。

### 19.5 期间的一处工具链修正

`Makefile` 的 `SDK_DIR` 原先硬编码 node v24.21.0 的路径,node 升到 v24.22.3 后
找不到 SDK。改为**自动探测**已安装的版本(`ls -d .../versions/node/*/...` 取
最高版本),避免每次 node 升级都断。

## 20. Round 10:`.acl` 文本规则格式,与一个被格式掩盖的命名空间冲突

### 20.1 决定(用户 2026-12-20 批准的顺序)

四步顺序:① 格式与解析器 → ② 规则库目录/导入 → ③ commit 进窗口 + 审批队列 → ④ LuCI。
本节完成第 ① 步。

- 格式:一行一条 `<access> <object-glob> <method-glob> [confirm] [# rationale]`,
  `access` ∈ `read|write|deny`,`#` 开始注释;**层由所在目录决定**,不由文件内容决定。
- 不引入 YAML(设备上没有解析器),也不改层语义 / glob / 默认拒绝。
- 旧的 JSON 规则仍可读,可与 `.acl` 混放 —— 迁移不需要一次到位。

### 20.2 实现

- `mcpd/src/acl_engine.c`:`next_tok()` / `parse_acl_line()` / `load_acl_file()`,
  `layer_for()` 与 `rule_make()` 从 `parse_rule()`(JSON)抽出,两种格式共用。
  `load_dir()` 现在同时加载 `*.acl` 与 `*.json`(`name_is_acl()` 判定)。
  格式错误的行 **MCP_WARN 并跳过**,绝不部分生效。
- `mcpd/src/acl_engine.h`:格式与错误行为的文档注释。
- `mcp-hints-core/files/acl/core/`:6 个 `.json` 换成 6 个 `.acl`
  (00-deny-dangerous / 10-self-inspection / 20-network-read / 30-system-read /
  40-mcp-meta / 50-uci-write),旧 JSON 已删除。
- `tests/fixtures/acl_text/{core,auto}/` + `test_acl.c::test_text_format()`,
  覆盖注释、确认标志、层优先级、非法行跳过、JSON 共存。
- `README.md` 新增「规则文件格式」一节。

### 20.3 过程中发现的真实缺陷:工具 ACL 主体与 ubus 对象同一个命名空间

迁移时发现:`00-deny-dangerous.json` 里的
`{"match":{"object":"uci","method":"set"},"access":"deny"}` 同时会封死 `uci_set`
**工具本身** —— 因为工具的 ACL 主体恰好也是 `("uci","set")`。探针确认输出
`uci set -> access=deny layer=core-deny`;`uci.commit/apply`、`mcpd.*` 同理。
也就是说,在旧格式下"deny 掉 uci.set 这条 ubus 路径"与"deny 掉 uci_set 工具"
是同一件事,运维根本没法只做其中一件。

修正(两层):

1. `mcp_tools.c::tool_ubus_call` 在 ACL 检查**之前**就拒绝保留对象
   `uci` / `mcp` / `mcpd`(错误文本明确指出应改用专用工具)。
2. `00-deny-dangerous.acl` 删掉 `uci` 与 `mcpd` 的 deny 行 —— 通用通道已经进不去。

这样"工具主体与真实 ubus 对象同名"的碰撞永远不会被一条 ACL 规则变成旁路。

### 20.4 验证

| 层 | 结果 |
| :--- | :--- |
| `make test` | 4 套全绿(`test_acl` 从 42 → **60 checks**,含新的文本格式用例) |
| `make e2e` | **64/64** |

### 20.5 下一步(第 ③④ 步;第 ② 步见 §21,第 ③ 步见 §22)

- ② ✅ 规则库目录 + 导入 —— 见 §21
- ③ ✅ `uci_commit` 落盘后自动 arm 回滚窗口 + confirm 规则改走审批队列 —— 见 §22
- ④ ✅ `luci-app-mcpd`(ucode rpcd 直接读写文件 + `ubus call mcpd reload`) —— 见 §23

## 21. Round 11:规则库目录与运维侧导入(第 ② 步)

### 21.1 决定

- 规则库 = `acl/auto/<库名>/` 子目录。加载器递归到 `ACL_DIR_MAX_DEPTH = 2`
  层,目录内条目**按名称排序**后处理(同层先匹配者胜,顺序必须可复现)。
- 导入是**人的操作**:`/usr/sbin/mcp-acl-import`(add / remove / list / check)。
  刻意不做成 MCP 工具 —— 安装规则库要写 `acl/auto/`,而 AI 客户端本身就不能
  写这个目录;做成工具等于让 AI 给自己授权。
- 校验由 mcpd 自己做:`mcpd --check-acl DIR` 把 DIR 当作 auto 源加载,打印
  规则表与"已在当前策略中"的条数,有格式错误行时 rc=1。
- 脚本先拷进 `acl/.import.XXXXXX`(隐藏目录,**不在**被监听的 auto 树里),
  校验通过才 `mv` 进 `acl/auto/<库名>`;失败时清理暂存,绝不留下半成品。
- 库名只允许 `[A-Za-z0-9._-]`,拒绝 `/`、`..`、空格、空串。
- 加载器结构体新增 `parse_errors` 计数(每条错误行计一次),供 `--check-acl`
  判定 rc。

### 21.2 热重载:子目录监听 + 递归指纹

`inotify` 不递归，因此 `mcp_reload.c` 补了两处，否则规则库里的编辑不会被自动发现：

- `refresh_sub_watches()`：对 4 个基础目录的一级子目录各自
  `inotify_add_watch(WATCH_MASK)`，在启动与**每次基础目录事件后**刷新
  （新建的库目录从此也被监听）。
- 轮询兜底的 `config_signature()` 改为 `hash_dir_tree()` 递归到 2 层，
  否则规则库目录内文件的修改永远不改变指纹。
- 日志 `watching via inotify: ... libraries=N`。

### 21.3 测试与验证

| 层 | 结果 |
| :--- | :--- |
| `make test` | 4 个 C 套件全绿（`test_acl` 66 checks）+ `test-import` 23 checks |
| `make e2e` | **64/64** |

- 单元夹具 `tests/fixtures/acl_text/auto/libdemo/extra.acl` 证明递归加载与
  `parse_errors == 4`。
- `tests/e2e/acl_import_test.py`（23 checks，挂 `make test` 的 `test-import`）：
  add / list / 重复拒绝 / 非法库名 / `check` 不安装 / 校验失败的暂存清理 /
  单文件 / 无规则文件 / remove / 用法。
- test-vm 重新部署（79 888 B 二进制 + `mcp-acl-import` + 6 个 `.acl`，删旧
  `.json`）：
  - `mcpd --check-acl /usr/share/mcp/acl/core` → `31 rule(s), 0 malformed line(s)`
  - `mcp-acl-import add/list/remove` 全通
  - 纯 inotify 探针（**不调用** ubus reload）：`mkdir acl/auto/probe2` + 写
    `deny uci get` → 1.5s 后 `uci_get` 从允许变拒绝；`rm -rf` 后恢复允许 **PASS**

## 22. Round 12:commit 进回滚窗口 + confirm 规则走审批队列(第 ③ 步)

### 22.1 A 部分:`uci_commit` 默认开启回滚窗口

- `uci_commit` 新增 `rollback`(默认 **true**)与 `timeout`(默认 30,夹取
  1..600)参数,与 `uci_apply` 同一套语义:落盘前先做快照,之后若超时未确认就
  还原到第一次变更前的配置。
- `mcp_rollback_arm()` 在窗口已 armed 时**不再报错**,而是复用现有窗口并返回
  剩余秒数(日志 `rollback window already armed; %d s left until auto-revert`);
  因此 `commit → apply` 落在同一个窗口里,不会因为"已经有窗口了"而失败。
- `uci_bridge_commit()` 若 commit 本身失败且此前未 armed,则立即
  `mcp_rollback_confirm()` 撤掉刚开的空窗口,不留"没落盘却仍会回滚"的状态。
- 响应带 `rollback_armed` 与 `timeout_seconds`,客户端能直接知道窗口是否开着。

### 22.2 B 部分:confirm 规则 → 审批队列

- 新模块 `mcpd/src/mcp_approval.c/.h`(可移植:libc + json-c)。`mcp_tools.c` 的
  `confirm` 分支从"直接拒绝"改为调用 `mcp_approval_gate()`:
  - 无 `approval` 参数:暂存 `acl/pending/approval-<id>.json`,返回解释文本
    (含 id 与重试方法),**不执行**;同一调用的重复请求去重,队列满(32)拒绝。
  - 带 `approval` id:要求记录 `kind == "approval"`、`status == "approved"`、
    未过期、且 `tool`/`object`/`method`/arguments 全部吻合;通过后先
    `unlink`(一次性消费)再放行。
  - 不带 id 的调用若正好有已批准且匹配的记录,也直接消费放行。
  - 记录 id 为 `/dev/urandom` 的 8 位 hex,`O_EXCL` 创建。
- 调用身份(工具名、原始参数、requester)由分派器填入 `mcp_tool_ctx`;
  `resources/read` 等没有调用身份的路径保持 fail-closed 旧行为。
- 运维侧 CLI(与 `--check-acl` 同层,目录取自 `MCPD_ACL_PENDING`):
  `mcpd --approvals` / `--approve ID` / `--deny ID`;批准默认 300 s 有效
  (`MCP_APPROVAL_TTL_DEFAULT`),上限 3600 s。LuCI 页面是下一步 ④。
- 未选用 MCP elicitation 作为确认通道:客户端对 elicitation 的支持不一致,
  且审批必须能跨客户端、跨会话生效,所以落在文件队列上。

### 22.3 验证

| 层 | 结果 |
| :--- | :--- |
| `make test` | 5 个 C 套件全绿(`test_approval` 41 checks、`test_protocol` 190 checks)+ `test-import` 23 checks |
| `make e2e` | **75/75**(新增 confirm 全流程与 `uci_commit` 默认窗口断言) |
| `make sdk-verify` | 30/30(开发机) |
| 交叉编译(build-host) | strip 后 **92 176 B**,sha256 `9937c73d…f6c7` |
| test-vm 部署 | `/usr/sbin/mcpd` 已更新;`--approvals` / `--approve` / `--help` 正常 |
| test-vm SDK 验证 | **32/32** |
| test-vm 审批流程 | `tests/e2e/device_approval_test.py` **11/11**:暂存 → 未批准拒绝 → `mcpd --approve` → 放行且消费 → 重放拒绝 |

## 23. Round 13:luci-app-mcpd(第 ④ 步)

### 23.1 形态

**后端 = rpcd 的 ucode 插件 `luci.mcpd`**(经 rpcd 的 ubus 对象),**前端 = LuCI JS view**。
不新开端口、不改 mcpd 的 ubus 面:所有文件读写都由 rpcd 侧的 ucode 完成,
`reload` 只是 `ubus call mcpd reload`(mcpd 未运行时返回 `reloaded:false` 而非报错)。

四个页面(菜单 `admin/services/mcpd`,权限依赖 `luci-app-mcpd`):

| 菜单 | 文件 | 做什么 |
|:---|:---|:---|
| Rule files | `mcpd/rules` | 浏览/编辑/另存/删除 core 与 auto 规则文件(存储前必须过 `mcpd --check-acl`) |
| Approvals | `mcpd/approvals` | 审批队列:列表(待批/已批)、批准(可调 TTL 1..3600 s)、拒绝 |
| Rule libraries | `mcpd/libraries` | 创建/删除规则库,编辑库内文件,导出/导入 JSON bundle |
| Status | `mcpd/status` | mcpd 是否存在、core 规则数与格式错数、hints/plugins 数、待批数 |

### 23.2 实现要点与三个坑

- 写路径一律 **staging → 校验 → rename**:暂存目录建在 `acl/` 根下
  (`.stage.XXXXXX` / `.import.XXXXXX`),mcpd 的 inotify 只监听 `core/`、`auto/`,
  所以 staging 不会触发重载;`mcpd --check-acl <staging>` 子进程返回 0 malformed
  才 `rename` 到目标,非法内容原样报回 `INVALID_RULE`(带 mcpd 的出错行)。
- 路径组件白名单 `[A-Za-z0-9._-]`,库名拒绝 `.`/`..`,文件名必须以 `.acl` 结尾。
- 审批批准直接改写 `acl/pending/approval-<id>.json` 的 `status/approved_at/expires_at`,
  字段与 `mcp_approval.c` 完全一致,TTL clamp 到 `1..3600`、默认 300 s。
- **坑 1**:OpenWrt feed 扫描靠 grep 包 Makefile 里的 `call BuildPackage` 字样;
  用 `luci.mk` 时 BuildPackage 由 luci.mk 自己调用,必须在末尾补注释行
  `# call BuildPackage - OpenWrt buildroot signature`。
- **坑 2**:rpcd 的 `rpc_ucode_validate_call_args` 按方法 `args` 类型提示校验入参;
  未声明的键或类型不符直接 `Invalid argument`(没有 `args` 的方法只接受空消息)。
- **坑 3**:`write` 工具落盘默认 0600,安装进 LuCI 的文件必须是 0644。

### 23.3 验证

| 层 | 结果 |
| :--- | :--- |
| `luci-app-mcpd-0.1.0-r1.apk` | noarch 包安装到 test-vm,`ubus list` 出现 `luci.mcpd` |
| 真机 ubus 往返 | create/save(合法 + 非法 INVALID_RULE)/export/import(重复 EXISTS、非法拒绝)/delete;core 临时文件往返;approve/deny |
| 真机审批链路 | 经 `luci.mcpd approve` 批准 → 带 id 重试放行 → 记录被消费 → 拒绝后清空 |
| 会话 ACL | 只授 `get_status` 的会话经 `https://127.0.0.1/ubus` 放行,`delete_library` 被 rpcd 以 `-32002 Access denied` 拒绝 |
| 页面/静态资源 | 带 `access-group` 授权的会话取 `admin/services/mcpd/status` 得 200;无会话 403;`common.js` 200 |
| 回归脚本 | `tests/e2e/device_luci_test.py` **15/15** |

**未做**:浏览器内人工点过页面(test-vm 的 root 有密码,需用户登录 LuCI 确认渲染与交互)。

## 24. Round 14:真正装到 test-vm(192.0.2.10)+ LuCI common.js 修复

### 24.1 地址更正:此前部署到了 router 主路由

用户指出"test-vm(192.0.2.10)没有安装痕迹"后核对:`~/.ssh/config` 里的
`Host test-vm`(`router.example.invalid:19722`)指向 **router 主路由 192.0.2.1**,
而真正的 **test-vm 是 192.0.2.10**,同样开的是 **19722** 端口、同一把密钥
(`~/.ssh/id_ed25519`),22 端口是关闭的。因此之前 §13/§18/§19/§22
的"test-vm 部署与验证"实际都发生在 router 上;因两台机器库 ABI 同为
`libubox/libubus/libblobmsg_json .so.20260523`,同一份二进制在两边都跑得起来,
这个错误才延迟暴露。test-vm 真机:OpenWrt SNAPSHOT r35062、kernel 6.18.36、
`/usr/lib/libjson-c.so.5.4.0`、`libuci.so.20250120`。

连接方式(后续统一):

```bash
ssh -F ~/.ssh/config -p 19722 \
    -i ~/.ssh/id_ed25519 root@192.0.2.10
# 测试脚本:
MCPD_SSH_HOST=192.0.2.10 \
MCPD_SSH_OPTS="-p 19722 -i ~/.ssh/id_ed25519 -l root" \
MCPD_SSH_REMOTE='/usr/sbin/mcpd -f' ...
```

### 24.2 旧 ABI 重建(build-host)

- 拉取 `https://github.com/openwrt/ubus.git`(`795b32b`,2026-05-23)与
  `dl/libubox-2026.05.23~1fe93d2f.tar.zst`,用现工具链交叉编译进
  `~/vm101-abi/prefix`。
- **坑**:CMake `find_library(json)` 会抓到 host 的 glibc `libjson-c.a`,链接报
  `__*_chk` / `__isoc23_strtoull` 未定义;必须显式
  `-Djson=$STAGING_DIR/usr/lib/libjson-c.so`,并设 `STAGING_DIR` 与
  `PKG_CONFIG_{LIBDIR,SYSROOT_DIR}` 指向目标 sysroot。
- 重编 `mcpd`:NEEDED 变为设备自带的 `.so.20260523`;strip 后 **93 280 B**,
  sha256 `213cb161…c865b`(副本 `build/mcpd-vm101`)。

### 24.3 部署与验证(真 test-vm)

通过 `tar | ssh` 展开到 `/`:新 `/usr/sbin/mcpd`、`mcp-acl-import`、6 个 `.acl`
(删掉旧 `.json`)、4 个 hints、新建 `/usr/share/mcp/plugins`、`luci.mcpd` ucode、
`acl.d`/`menu.d` JSON 与 5 个 view JS;清 LuCI 缓存并 `rpcd reload`。
`mcpd --check-acl /usr/share/mcp/acl/core` → 31 rules / 0 malformed。

| 验证 | 结果 |
| :--- | :--- |
| `device_luci_test.py`(test-vm) | **15/15** |
| `sdk_client_verify.mjs --device`(test-vm) | **32/32**(真实 ubus **55** 对象) |
| `device_approval_test.py`(test-vm) | **11/11** |
| 插件设备探针(test-vm) | **5/5**(临时 `plugins/testdemo.json` + `acl/auto/99-testdemo.acl`,跑完已删) |

### 24.4 router 页面 `TypeError` 与 common.js 契约

- 现象:`https://router.example.invalid:36405/.../luci.js:175`:
  `TypeError "view.mcpd.common" factory yields invalid constructor`。
- 根因:`luci.js` 对每个模块工厂结果调用 `Class.isSubclass(_class)`
  (`typeof=='function' && prototype instanceof this`);`common.js` 返回了裸对象
  字面量。修复:`'require baseclass';` 后 `return baseclass.extend({ ... })`。
- 回归守护:`tests/e2e/luci_module_contract_test.mjs` 用 LuCI 同一判定
  (`isSubclass`)检查 `view/mcpd/*.js` 的 5 个模块(6/6);把 common.js 改回裸对象
  做变异测试后该脚本立即红(5/6,`mutation_rc=1`),证明断言有效。
  已接入 `make test`(`luci-check` 目标)。
- `luci-app-mcpd/Makefile` 的 `PKG_RELEASE` 1→2;重编
  `build/luci-app-mcpd-0.1.0-r2.apk`(10 676 B,sha256 `2d540b51…8b95`),
  router 已 `apk add --allow-untrusted --no-network` 升级(r1→r2),
  `/www/luci-static/resources/view/mcpd/common.js` 已含 `baseclass`。
- `tests/e2e/plugin_device_probe.mjs` 补上 `MCPD_SSH_OPTS` 支持(与
  `sdk_client_verify.mjs` 一致),便于非 22 端口设备。

## 25. Round 15:六项体验/运维需求 + 显式依赖闭包

### 25.1 需求(用户 m02568 六项 + m02616 一条)

用户提出六项改进:(1) 规则库支持显式顺序/清单(primary/fallback)而不是只靠
目录名排序;(2) 规则库/Hint 库支持从仓库同步(含私有仓库 token);(3) 中文界面
(英文专有名词保留并括注中文);(4) 规则库/Hint 库单独建仓,主仓通过 git 子模块
引用;(5) 规则库管理界面支持顺序编辑;(6) 所有运行期后端依赖由 luci-app-mcpd
显式声明,选完 LuCI 插件不需手动逐个勾选后端服务(m02616)。同时把 hints 加载器
与 `mcpd --check-hints` 改为递归扫描子目录,LuCI Status 计数同步递归。

### 25.2 数据仓与子模块

- 新建 Forgejo 仓库 `openwrt-shellmcp-acl`(main `d7a44cb2…`,`core/*.acl` + README)
  与 `openwrt-shellmcp-hints`(main `605dacbe…`,core/*.json + README)。
- 主仓 `mcp-hints-core/files/{acl,hints}` 改为 git 子模块;克隆后须
  `git submodule update --init --recursive`;feed 需同步子模块内容。

### 25.3 显式依赖闭包(luci-app-mcpd)

`luci-app-mcpd/Makefile` 的 `LUCI_DEPENDS` 现为:

```
+luci-base +mcpd +mcp-hints-core +rpcd +rpcd-mod-file +rpcd-mod-luci
+rpcd-mod-ucode +cgi-io +ucode +ucode-mod-fs +ucode-mod-log +ucode-mod-uci
+ucode-mod-ubus +ucode-mod-html +liblucihttp-ucode
```

安装 luci-app-mcpd 不再需要手动勾选后端服务;`mcpd` 依赖补上
`+uclient-fetch`(mcp-sync 下载回退方案之一)。三个包 `PKG_RELEASE`:
mcpd r2、mcp-hints-core r2、luci-app-mcpd r3。用 `apk adbdump
luci-app-mcpd-0.1.0-r3.apk` 核对,包元数据 `depends` 16 项,包含上述
全部运行时后端(cgi-io、liblucihttp-ucode、luci-base、mcp-hints-core、mcpd、
rpcd、rpcd-mod-file、rpcd-mod-luci、rpcd-mod-ucode、ucode、ucode-mod-fs/html/
log/ubus/uci 及 libc)。

### 25.4 规则库加载顺序(libraries.conf)与 ucode 前向引用坑

- 加载器:`acl/auto/libraries.conf` 存在时只加载其中列出的库:先按清单顺序的
  `primary`,再按顺序的 `fallback`(同层先匹配者胜);未列出库忽略。清单不存在
  时保持旧行为(按库名排序全部子目录)。解析错误计入 `parse_errors`。单测
  `test_manifest_order`(test_acl 87 checks)。
- 运维脚本 `mcp-acl-import` 新增 `reference <lib> <primary|fallback>` /
  `unreference <lib>`;`add` 在清单存在时追加 `fallback <name>`,`remove` 删除清单行;
  `list` 显示顺序与 unlisted。`tests/e2e/acl_import_test.py` 补 13 项 manifest 检查。
- LuCI 后端新增 `get_library_order` / `set_library_order`(`order` 为 JSON 字符串,
  `''` 删除清单;未知库 `NOT_FOUND`、重复 `DUP`、非法名 `BAD_NAME`、写失败
  `WRITE_FAILED`);`get_status` 每库带 `mode`(legacy/primary/fallback/unlisted),
  前端 `libraries.js` 可上移/下移/移入 primary/fallback 并保存。
- **实测坑(uCode 前向引用)**:新增 `write_manifest()` 在源码第 153 行调用了定义在
  第 262 行的 `write_file_atomic()`;经由 ubus 调 `set_library_order` 时 rpcd
  返回 `-9`(unknown error,ubus CLI 退出码 247),stderr 无提示;在设备上用
  ucode 直接调用才打印 `Reference error: access to undeclared variable
  write_file_atomic`。把 `write_file_atomic` 移到第一次引用之前(紧跟 `now()`)后
  恢复正常。`device_luci_test.py` 新增 3b 段(10 项)覆盖 order 全流程,成为该坑
  的回归守护。

### 25.5 mcp-sync(仓库同步)与私有仓 token

- `mcpd/files/mcp-sync`(纯 shell,安装为 `/usr/sbin/mcp-sync`)从
  `/etc/mcpd/sync.d/*.conf` 读取 `KIND=acl|hints`、`NAME`、`URL`、`SHA256`、
  `TOKEN`/`TOKEN_FILE`;支持 https、file:// 与本地路径;下载优先 curl,回退
  uclient-fetch/wget;私有仓库 token 通过 `Authorization: token ...` 请求头发送,
  绝不进 URL/argv/日志(`--list` 打印 `token=none|***` 形状)。
- 下载后解包到 `acl/.sync.XXXXXX` / `hints/.sync.XXXXXX`,剥离单层顶层目录与
  README/噪音,经 `mcpd --check-acl` / `--check-hints` 校验(新增 `--check-hints`
  干跑入口),SHA256 不符/校验失败保留旧副本并报错;成功后原子替换并
  `ubus call mcpd reload`;失败清理暂存目录。
- procd 服务:`/etc/init.d/mcpd-sync`(USE_PROCD,`mcp-sync --daemon`),
  `/etc/mcpd/sync.conf` 的 `SYNC_INTERVAL`(默认 21600 秒),
  `/etc/mcpd/sync.d/README` 样例;`mcpd` 的 conffiles 收录 sync.conf 与 README,
  postinst 启用并启动 mcpd-sync,prerm 停止并禁用。
- 本机 e2e:`tests/e2e/mcp_sync_test.py` 28 checks(含 tar 升级、sha256 失配、
  坏规则拒绝保留旧副本、list 不泄露 token、配置错误、单源失败不影响其它源、
  无 `.sync.*` 残留);设备实跑:临时 `MCP_ACL_ROOT=/tmp/synctest/acl` +
  `file://` 归档,`mcp-sync --all` 安装 `auto/demo/x.acl` 并提示
  `ubus call mcpd reload failed (is mcpd running?)`(test-vm 未常驻 mcpd,属预期)。
- 设备上 `/etc/init.d/mcpd-sync start` → `status: running`,`pgrep` 见
  `/bin/sh /usr/sbin/mcp-sync --daemon`。

### 25.6 Hints 递归加载与计数

- `hints_loader.c` 递归扫描 `hints/auto/<库>/**/*.json`(上限深度 2),`mcpd
  --check-hints DIR` 干跑;LuCI `get_status.hints.core/auto` 用递归
  `count_json_files(...,0)`。单测 `test_hint_library_subdirectories`(test_hints
  67 checks)验证嵌套加载、深度超限忽略与 parse_errors=0。

### 25.7 中文界面(i18n)

- 新增 `luci-app-mcpd/po/zh_Hans/mcpd.po`(102 条,含菜单标题与全部 `_()` 字符串)
  与 `po/templates/mcpd.pot`;由 luci.mk 自动生成翻译包
  `luci-i18n-mcpd-zh-cn-0.261220.54254.apk`(lmo 4 712 B)与
  `luci.languages.zh_cn`;专有名词中文译名后括注英文(如
  `规则库（Rule libraries）`、`MCPd 审批队列（Approval queue）`)。
- 设备部署 lmo 至 `/usr/lib/lua/luci/i18n/mcpd.zh-cn.lmo`。

### 25.8 构建与 test-vm 部署验证(2026-12-20)

build-host 构建(`make defconfig` 后)产物(40 秒内全部成功,见
`build/build-host-build.log`):

| 包 | 大小 | sha256 |
| :--- | ---: | :--- |
| `mcpd-0.1.0-r2.apk` | 51 474 B | `1b9bacd6…4cf3d4` |
| `mcp-hints-core-0.1.0-r2.apk` | 4 657 B | `b95dd3b7…a565f4` |
| `luci-app-mcpd-0.1.0-r3.apk` | 13 276 B | `d870033b…6b8b0`(修复 ucode 前向引用后重编) |
| `luci-i18n-mcpd-zh-cn-0.261220.54254.apk` | 3 504 B | `5f3d7572…c3b655` |

- **构建坑**:`mcpd/Makefile` 安装 `/etc/init.d/mcpd-sync` 前漏了
  `$(INSTALL_DIR) $(1)/etc/init.d`,首次构建报
  `install: invalid target '.../etc/init.d/mcpd-sync': No such file or directory`;
  补上后通过。
- test-vm 仍是旧 ABI(`libubox/libubus/libblobmsg_json .so.20260523`),默认构建的
  mcpd 需要 `.so.20260721/.so.20260925`,故继续用
  `~/vm101-abi/prefix` 交叉重编:`/usr/sbin/mcpd` 97 376 B,
  sha256 `a6007ff3558bb5a58ef70a24fa5ce8931fbf052318291ccd54f0183fd16bc9d3`。
- 部署(`tar | ssh` 展开到 `/`):mcpd、mcp-acl-import、mcp-sync、mcpd-sync init、
  `/etc/mcpd/{sync.conf,sync.d/README}`、`luci.mcpd`、acl.d JSON、5 个 view JS、
  `mcpd.zh-cn.lmo`、新建 pending/plugins/auto 目录;清 LuCI 缓存并 reload rpcd。

| test-vm 验证 | 结果 |
| :--- | :--- |
| `device_luci_test.py`(含新增 3b order 段) | **25/25** |
| `sdk_client_verify.mjs --device` | **32/32** |
| `device_approval_test.py` | **11/11** |
| 插件设备探针(`plugins/testdemo.json` + `acl/auto/99-testdemo.acl`,跑完删除) | **5/5** |
| `mcpd --check-acl /usr/share/mcp/acl/core` | 31 rules / 0 malformed |
| `mcpd --check-hints`(core 与临时嵌套目录) | 4 objects / 10 methods / 0 malformed;嵌套 1 object / 5 methods |
| `mcpd-sync` init 启动 | running(procd) |

- 插件探针注意:插件工具的 ACL 主体是 `plugin.<plugin>` + 方法 `<tool>`
  (不是公开名 `<plugin>.<tool>`),故探针 ACL 写 `read plugin.testdemo info`。
- 本机验证:`make test` 全绿(5 个 C 单测 + acl_import + mcp_sync 28 + luci-check
  6/6);JS/JSON/sh 语法检查通过;lmo 文件已生成并随部署安装。

## 26. Round 16 — test-vm 跨快照升级(2026-12-20)

- **目标**:用户要求把 test-vm(192.0.2.10)从 r35062 升级到 build-vm(build-host)
  构建的最新快照;旧系统内核 6.18.36、squashfs + f2fs overlay、库 soname 为
  `.so.20260523`,而 build-vm 树产物需要 `.so.20260721/.so.20260925`。
- **升级镜像**:`~/openwrt/bin/targets/x86/64/openwrt-x86-64-generic-ext4-combined-efi.img.gz`
  (127 317 967 B,sha256 `1e072428da75523c8ac0744473bd1b7e98ff22bce7fb160bf7a9e97357ff6710`,
  version `r0-cd2c55e4`,kernel 6.18.55,ext4 全盘镜像 960 MB)。
- **保护措施**:`sysupgrade -b /tmp/vm101-backup.tar.gz`(26 535 013 B,sha256
  `be1e320dfa76bc964cf847165dec54c591eaa4df22cb3a2ed06a20ff4ce2b14f`,590 文件,
  本地保存 `build/vm101-pre-upgrade-20261220.tar.gz`);host 快照
  `qm snapshot 101 pre-sysupgrade-20261220`;`sysupgrade -T` 干跑 rc=0(提示
  `Partition layout has changed. Full image will be written.`)。
- **执行**:`sysupgrade -v /tmp/openwrt-new-ext4-combined-efi.img.gz` 输出
  `Commencing upgrade. Closing all shell sessions.` 后 ubus 调用报
  `(Connection failed)`;此后约 5 分钟处于写盘/重启窗口(期间 ping 通但端口全闭),
  最终新系统正常启动:SSH 19722 可用、`/etc/openwrt_release` = `r0-cd2c55e4`、
  kernel 6.18.55、根文件系统 `/dev/root ext4` 928.7 MB、`/boot` 16 MB vfat。
- **ABI 对齐**:新系统 `/lib/libubus.so.20260925`、`/lib/libblobmsg_json.so.20260721`、
  `/lib/libubox.so.20260721`、`/lib/libuci.so.20250120`;默认构建的 `.apk` 可直接安装,
  不再需要旧 ABI 专用二进制。
- **包差异(重要)**:新镜像自带 705 包(原 test-vm 安装 936 包)。409 个旧包缺失
  (含 `banip`、`ddns-go`、`luci-app-banip`、`luci-app-ddns-go`、`luci-app-ghfu`、
  `luci-app-uhttpd`、`luci-app-watchcat`、`watchcat`、`gcc`、`valgrind`、`openjdk11`
  及大量无线/内核 kmod),同时新增 180 包;配置已随 sysupgrade 备份恢复
  (`/etc/config/*`、`/etc/AdGuardHome.yaml`、`/usr/share/bandix*` 保留)。是否补装
  缺失包待用户决定。
- **mcpd 部署**:安装 build-vm 构建的 `mcpd-0.1.0-r2.apk`(51 474 B)、
  `mcp-hints-core-0.1.0-r2.apk`(4 657 B)、`luci-app-mcpd-0.1.0-r3.apk`(13 276 B)、
  `luci-i18n-mcpd-zh-cn-0.261220.54254.apk`(3 504 B),`apk add --allow-untrusted
  --no-network` 升级/安装成功;`/usr/sbin/mcpd` 94 393 B,sha256
  `fadb9efc31280186fd11d34e60c58e1b85800185ad37bb7c125e82bd5b7da641`。
  `mcpd-sync` init 自动启用并运行(`/bin/sh /usr/sbin/mcp-sync --daemon`)。
- **test-vm 验证**:`device_luci_test.py` **25/25**、`sdk_client_verify.mjs --device`
  **32/32**、`device_approval_test.py` **11/11**、插件设备探针 **5/5**
  (`plugins/testdemo.json` + `acl/auto/99-testdemo.acl`,跑完已删)、
  `mcpd --check-acl /usr/share/mcp/acl/core` 31 rules / 0 malformed、
  `--check-hints /usr/share/mcp/hints/core` 4 objects / 10 methods / 0 malformed。
- **已知异常**:`nginx` init 因缺少 `/etc/nginx/nginx.conf` 未启动(当前 LuCI 由
  `uhttpd` 提供 443 HTTPS,访问 200);旧 `luci-app-*` 与部分服务的包缺失见上。

## 27. Round 17 — LuCI 仓库同步界面 + 拉取预览(2026-12-20)

- **需求(用户 m03570)**:LuCI 需提供规则库/提示库的仓库地址输入位置和**拉取到的规则内容预览**
  (类比 qBittorrent 的「自动添加 URL 中的 trackers」),Hints 与 ACL 各一个默认仓库地址。
- **默认仓库**:`https://github.com/FeiGenb/openwrt-shellmcp-acl` 与
  `https://github.com/FeiGenb/openwrt-shellmcp-hints`;后端
  `list_sync_sources` 返回 `defaults` 字段(写死为默认值,只读)。仓库页面 URL 由
  `mcp-sync::resolve_url` 规范化:去末尾 `/` 与 `.git`,若不是归档文件名则改写成
  Forgejo/Gitea 归档 API `<scheme>://<host>/api/v1/repos/<owner>/<repo>/archive/main.tar.gz`;
  `file://` 与本地路径直接使用。
- **`mcp-sync` 增强**:新增 `ENABLED`(0/false/no 时 `--all`/daemon 跳过,显式传入 conf
  仍同步;`--list` 输出 `enabled=0/1`),`--preview KIND NAME URL [SHA256]`(下载→解包→
  校验,把文件放在预览区并输出路径,**不安装、不 reload**),`prepare_library` 抽取为
  公共函数。
- **LuCI 后端(`luci.mcpd`)新增 5 个方法**:
  - `list_sync_sources {}` → `{ok, defaults:{acl,hints}, interval, sources:[{file,kind,name,url,enabled,sha256,token_set}]}`
  - `save_sync_source {kind,name,url,enabled,sha256,token}`:校验 kind/name/url(默认 `https?://`/`file://`/`/`),按
    `acl-<name>.conf`/`hints-<name>.conf` 原子写入 `SYNC_CONF_DIR`;token 非空时写
    入 `TOKEN_FILE` 指向的独立文件并 `fs.chmod(..., 0o600)`(**不回显**,空 token 保留旧文件);
    `enabled` 0 时只写 `ENABLED=0`。
  - `delete_sync_source {file}`:删 conf 及其引用的 token 文件(限制在 sync 目录内)。
  - `preview_sync_source {file,kind,name,url,sha256,token}`:执行 `mcp-sync --preview`
    到临时目录,返回最多 64 个文件、每文件最多 256 KiB、总计 1 MiB 的内容(防止把
    大仓库塞进 LuCI 响应),之后删除临时目录。
  - `run_sync {file}`:执行 `mcp-sync <conf>`(输出并返回 `ok/exit_code`),失败返回
    `ok:false` + `detail`。
- **LuCI 前端**:新增 `view/mcpd/sync.js`(菜单 `Services → MCPd → Repository sync`,
  order 35);ACL read 增加 `list_sync_sources` 等,write 增加 save/delete/preview/run。
  页面包含 ACL 与 Hints 两个卡片(仓库 URL 输入框预填默认仓库),按钮「拉取并预览」
  (展开显示每个文件内容与字符数,不安装)、「保存来源」「保存并立即同步」;已保存
  来源表格显示 kind/name/URL/enabled/token_set,每行支持预览(按已保存配置)/立即同步/
  启停(重写 ENABLED)/删除。前端不处理令牌明文回显。
- **i18n**:`po/zh_Hans/mcpd.po` 与 `po/templates/mcpd.pot` 增加全部新词条(157 条)。
- **测试**:`tests/e2e/mcp_sync_test.py` 全部通过(预览、ENABLED 跳过、仓库 URL 改写
  经本地 HTTP 服务器断言请求路径为 `/api/v1/repos/owner/repo/archive/main.tar.gz`);
  `device_luci_test.py` 新增 3c 段(列表默认值、本地归档预览、保存后 0600 token 文件
  且 conf 不含明文、令牌不回显、禁用后重存保留 token、立即同步安装、删除清 token)。
  本地 `make test` 全绿(5 个 C 单测 + acl_import + mcp_sync + luci-check 7/7),
  `make e2e` **75/75**。
- **构建与 test-vm 部署(2026-12-21)**:build-host 交叉编译产出
  `mcpd-0.1.0-r3.apk`(52 647 B,sha256 `c21c3580...`)、
  `mcp-hints-core-0.1.0-r2.apk`(4 657 B,sha256 `b95dd3b7...`)、
  `luci-app-mcpd-0.1.0-r4.apk`(18 400 B,sha256 `81e20a71...`)、
  `luci-i18n-mcpd-zh-cn-0.261220.57585.apk`(4 923 B,sha256 `3ec0d99a...`);
  `apk add --allow-untrusted --no-network` 升级到 test-vm(192.0.2.10) 成功,
  `luci.mcpd` 36 077 B、`sync.js` 11 132 B、`mcp-sync` 14 481 B、
  `mcpd.zh-cn.lmo` 7 528 B。
- **test-vm 验证**:`device_luci_test.py` **36/36**(含同步来源 3c 段)通过。
- 注:测试首轮暴露三处测试自身问题(归档顶层目录预期、设备无 `stat -c` 改用
  `ls -l` 模式位、安装路径预期),已修正后复跑通过;产品代码无需改动。
- **文件**:`mcpd/files/mcp-sync`、`luci-app-mcpd/root/usr/share/rpcd/ucode/luci.mcpd`、
  `luci-app-mcpd/htdocs/luci-static/resources/view/mcpd/{sync.js,common.js}`、
  `luci-app-mcpd/root/usr/share/luci/menu.d/luci-app-mcpd.json`、
  `luci-app-mcpd/root/usr/share/rpcd/acl.d/luci-app-mcpd.json`、
  `luci-app-mcpd/Makefile`(PKG_RELEASE=4)、`mcpd/Makefile`(PKG_RELEASE=3)、po 文件。

## 28. Round 18 — 私有仓库 URL 配置说明与令牌路径加固(2026-12-21)

- **背景**:用户询问私有仓库来源的 URL 配置是否有说明。此前只在 README/示例里简略提到
  `TOKEN_FILE`,LuCI 表单只有一句 "Forgejo/Gitea 页面 URL 或归档 URL" 与"只读令牌"。
- **补全的说明**:
  - `README.md` 新增「私有仓库来源(Forgejo/Gitea)」小节:令牌生成步骤(Forgejo
    `read:repository` / Gitea `repo` 只读)、URL 两种写法(仓库页面 URL 自动改写成
    `…/api/v1/repos/OWNER/REPO/archive/main.tar.gz`,或直接归档 URL)、LuCI 填写步骤、
    手工 conf + 0600 token 文件写法、非 `main` 分支需直接填归档 URL、`file://` 不需要令牌。
  - LuCI `sync.js` 增加两段帮助文案(私有仓库 URL 与自动转换示例、Forgejo/Gitea
    生成只读令牌入口、编辑时留 empty 保留旧令牌),并补全 `po/zh_Hans/mcpd.po` /
    `po/templates/mcpd.pot` 翻译。
  - `mcpd/files/mcpd-sync.d.README` 增加仓库页面 URL 示例与私有仓库令牌生成说明。
- **令牌不进进程参数**:`mcp-sync` 的 curl 分支把 `Authorization: token ...` 头改由
  stdin 配置(`printf 'header = "Authorization: token %s"\n' | curl -K - ...`)传入,
  不再出现在 `/proc/*/cmdline`;注释同步修正。uclient-fetch/wget 分支仍使用
  `--header` 参数(保留兼容,文档注明不写入 URL/conf/日志)。
- **测试**:`mcp_sync_test.py` 新增本地 HTTP 私有仓库用例(要求
  `Authorization: token private-secret-token`,断言成功安装、请求头正确、stdout/stderr
  不含令牌、无令牌时 401 拒绝且不留下部分安装)。`make test` 全绿(5 个 C 单测 +
  acl_import + mcp_sync 全部检查 + luci-check 7/7),test-vm `device_luci_test.py`
  **36/36**;test-vm curl 8.22.0 验证 `-K -` 可读取 stdin 配置并返回 200。
- **部署**:build-host 重编 `mcpd-0.1.0-r4.apk`(53 201 B,sha256
  `fb6baba647b1a59c9bc01b29942bf7a46963b83ad678f47b04e3be47e4241a35`)、
  `luci-app-mcpd-0.1.0-r5.apk`(18 576 B,sha256
  `f9ee63295a91ca6cadad83770c067a70875934423bd9c5edd3068745abaad51a`)、
  `luci-i18n-mcpd-zh-cn-0.261220.58837.apk`(5 135 B,sha256
  `d5792f5f5fc6a13130d5945e9dd04d572983ec608ce58e7c2f1ac5abc997dda6`)并升级
  到 test-vm。

## 29. Round 19 — 多平台仓库 URL 解析与令牌文件加固(2026-12-21)

- **背景**:用户(m03926)问两点:① OpenWrt 通常运行在 root 下,把令牌以 0600
  存于 `/etc/mcpd/sync.d/*.token` 是否不够安全、是否有加密存储方案;② 仓库页面
  URL 自动改写成 Forgejo/Gitea `api/v1/repos/.../archive/main.tar.gz` 是否适用于
  GitHub/GitLab/Gitee 及自部署仓库。
- **令牌安全结论**:OpenWrt 上 mcp-sync/rpcd/LuCI 全在 root 权限下,本机可解密的
  密钥同样对 root 可读,加密文件在防 root 场景下没有真实收益。改为**可执行的边界**:
  `mcp-sync` 读取 `TOKEN_FILE` 前强制校验模式 0600 与 root 属主
  (`check_token_file`,`ls -ln` 精确匹配 `-rw-------`);`/etc/mcpd/sync.d` 安装与
  保存时 chmod 0700(`mcpd/Makefile`、`luci.mcpd save_sync_source`);
  curl 认证头走 stdin 配置(`-K -`)不进 `/proc/*/cmdline`;令牌不进 URL/conf/日志
  (LuCI 永不回显)。README 明确说明不引入伪加密,建议最小权限令牌、轮换、HTTPS、
  SHA256 固定。
- **多平台 URL 解析**:`mcp-sync resolve_url` 改为设置 `RESOLVED_URL` /
  `RESOLVED_AUTH_NAME`(不打印),按主机解析:
  - GitHub(`github.com`,两段路径)→ `https://api.github.com/repos/O/R/tarball/HEAD`;
    `github.*` 自部署 → `<host>/api/v3/repos/O/R/tarball/HEAD`;认证头 `Authorization: token`。
  - GitLab(`gitlab.com`/`gitlab.*`,支持子组路径)→
    `<host>/api/v4/projects/<路径 / 替换为 %2F>/repository/archive.tar.gz`;认证头
    `PRIVATE-TOKEN`(不带 `token ` 前缀)。
  - Gitee(`gitee.com`)→ `https://gitee.com/O/R/repository/archive/HEAD.tar.gz`;
    认证头 `Authorization: token`。
  - 其它主机(Forgejo/Gitea 回退及自部署)→
    `<scheme>://<host>/api/v1/repos/O/R/archive/main.tar.gz`。
  - `.tar.gz/.tgz/.tar/.zip` 直链、`file://`、本地路径原样使用。
  - 新增 `mcp-sync --resolve-url <URL>` 输出 `url=...` / `auth=...`(不联网),
    用于排错与测试。
- **认证头**:`fetch_to` 增加第 4 参数 `auth_name`;GitLab 用 `PRIVATE-TOKEN: <token>`,
  其余 `Authorization: token <token>`;curl 经 `-K -` 传递时对 header 值转义,
  uclient-fetch/wget 仍用 `--header`。
- **测试**:`tests/e2e/mcp_sync_test.py` 新增 `--resolve-url` 8 组断言(Forgejo、
  GitHub 去 `.git`/尾斜杠、GitHub Enterprise、GitLab 子组 `%2F`、自建 GitLab、
  Gitee、直链不变、file:// 不变)与 0644 令牌文件拒绝用例;`make test` 全绿
  (mcp_sync 全部通过、luci-check 7/7、5 个 C 单测通过)。
- **文档**:README 同步篇改为平台表格 + 令牌安全说明与 `--resolve-url`;LuCI
  `sync.js` 帮助文案更新(GitHub/GitLab/Gitee/自部署 URL 与令牌权限说明),
  po/pot 同步(163 条);`mcpd-sync.d.README` 补充平台表与 0700/0600 权限要求。
- **设备测试**:`device_luci_test.py` 令牌文件检查追加同步目录 0700 断言。
- **版本**:`mcpd` PKG_RELEASE=6、`luci-app-mcpd` PKG_RELEASE=6(postinst 对已存在的
  `/etc/mcpd/sync.d` 也执行 `chmod 700`,避免升级时保留旧的 0755 目录权限)。
- **构建与部署(build-host → test-vm 192.0.2.10)**:
  - `mcpd-0.1.0-r6.apk` 54 785 B,sha256
    `cabc747baf442334da70e720853b3abdff5eab4b15c02f881363f0884c7ce288`;
    `luci-app-mcpd-0.1.0-r6.apk` 18 719 B,sha256
    `398b19901377b4b1ba503e34a29407f9cced8081dc2d93cb54fec5001f329c1d`;
    `luci-i18n-mcpd-zh-cn-0.261220.60431.apk` 5 454 B,sha256
    `7a7273592781c9404f83c67ce73068c701822d4e2607b99112b580204fb33751`。
  - test-vm 经 apk 升级 `mcpd r4→r6`、`luci-app-mcpd r5→r6`、i18n 同步升级;
    `/etc/mcpd/sync.d` 升级后为 `drwx------`(0700)。
  - `device_luci_test.py` **36/36** 通过(含 preview/save/list/run_sync/delete 与
    0700 目录、0600 令牌检查)。

## 30. Round 20 — 按设备已安装软件包自动过滤规则/Hints(2026-12-21)

- **需求**:规则库是通用的,但不同设备安装的软件包不同;同步时应只保留当前设备
  相关文件,而不是把整个仓库拉下来。`requires.conf` 放在库归档根目录,每行
  `<path-glob> <package> [package ...]`,匹配文件仅在列出的软件包**全部已安装**
  时保留;未列出的文件视为通用文件始终保留。清单本身在安装前移除。
- **检测**:`mcp-sync` 优先读取 `MCP_INSTALLED_PACKAGES_FILE`(测试/自定义镜像;
  显式指定但不可读会报错),否则读取 `/lib/apk/db/installed`(apk,支持 `P:` 与
  `p:` provides)或 `/usr/lib/opkg/status`(opkg,支持 `Package:` 与 `Provides:`),
  再否则把文件按普通文本按空白切词。找不到包数据库时打印警告并保留全部文件
  (向后兼容)。包名按 `A-Za-z0-9._+-` 校验,畸形 `requires.conf` 直接拒绝且不安装。
- **行为**:过滤后零文件时:`preview` 返回空文件列表;`sync` 若已有旧副本则删除
  并 reload(避免卸载软件包后残留陈旧规则),否则不安装;不再对空集合调用
  `mcpd --check-acl/--check-hints`(原先 mcpd 对空库报错)。日志记录已检测包数、
  逐文件跳过原因与 `kept X of Y file(s) after installed-package filtering`。
- **默认数据仓库**:`openwrt-shellmcp-acl` 新增 `requires.conf`
  (`core/60-airoha-npu-read.acl   luci-app-airoha-npu`),
  `openwrt-shellmcp-hints` 新增 `requires.conf`
  (`core/airoha-npu.json   luci-app-airoha-npu`);两个仓库 README、主仓库 README
  与 `mcpd-sync.d.README` 同步说明。
- **测试**:`tests/e2e/mcp_sync_test.py` 新增 7 项(plain list、apk `P:/p:`、
  opkg `Package:/Provides:`、preview 过滤、零匹配删除旧副本、缺失清单环境变量拒绝、
  畸形 `requires.conf` 拒绝、hints 过滤);`make test` 全绿(5 个 C 单测 +
  acl_import + mcp_sync + luci-check 7/7)。
- **版本与构建**:`mcpd` PKG_RELEASE=7;build-host 编译成功
  `mcpd-0.1.0-r7.apk` 57 319 B,sha256
  `bbc80d7cab7412390f84edfef0f8275f6ebd8b549a86a93a5ce006337d4c4c14`。
- **设备手工验证(test-vm 192.0.2.10)**:把新 `mcp-sync` 复制到 `/tmp` 后运行
  `requires.conf` 过滤用例(安装包 `luci-base`、缺失包 `definitely-not-installed-pkg`、
  通用文件 `generic.acl`):检测到 1544 个已安装包名,`kept 2 of 3`,仅安装
  `generic.acl`/`installed.acl`,`requires.conf` 未安装,日志输出跳过原因。
  当时 test-vm 的 apk 锁被另一个 adguardhome 安装进程占用,故 `mcpd-0.1.0-r7.apk`
  的 apk 升级尚未完成(部署后需再跑一次 `device_luci_test.py`)。
