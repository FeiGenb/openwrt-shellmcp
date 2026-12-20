/*
 * mcp_rollback.h - self-contained configuration rollback / 自带的配置回滚
 *
 * [Why we implement this ourselves / 为什么自己实现]
 * rpcd DOES have a server-side rollback timer, but reading its source shows the
 * entry conditions make it part of LuCI's session workflow, not a general ubus
 * facility:
 *
 *   if (!tb[RPC_T_SESSION])            return INVALID_ARGUMENT;   // a session is required
 *   glob() over the session savedir -> NOT_FOUND;        // that session must already hold the delta
 *   rpc_uci_apply_access(sid, &gl);                               // and it must carry `uci apply` ACL rights
 *
 * A session created by `session create` satisfies none of these: its savedir is
 * empty and it holds no ACL grants. Measured on a real OpenWrt device: apply
 * really did reload dnsmasq, yet nothing was ever rolled back.
 * The design brief says to "*reference* rpcd's apply implementation" -- so we
 * reference its semantics (snapshot, apply, revert on timeout) and implement
 * them ourselves, which needs no session and no ACL grant at all.
 * rpcd 确实有服务端回滚定时器,但读它的源码可见进入条件是 LuCI 会话工作流的一部分,
 * 而非通用 ubus 能力:必须有会话、该会话的 savedir 里必须已有 delta、且该会话必须有
 * `uci apply` 的 ACL 权限。`session create` 建的空会话三条都不满足(savedir 为空、
 * 无任何授权)。在真实设备上实测:apply 确实重载了 dnsmasq,但什么都没回滚。
 * 需求书写的是"**参考** rpcd 的实现",因此我们参考其语义(快照 → 应用 → 超时恢复)
 * 自行实现 —— 这样完全不需要会话,也不需要授权。
 *
 * [What this costs / 代价] mcpd now owns a snapshot directory and a timer. The
 * snapshot lives in tmpfs, so a reboot during the window simply leaves the
 * applied configuration in place -- which is the same outcome the user asked
 * for by applying it in the first place.
 * mcpd 因此要自己管理一个快照目录和一个定时器。快照放在 tmpfs,因此窗口期内重启
 * 只会让已应用的配置保留下来 —— 而保留正是用户当初应用它的意图。
 */
#ifndef MCPD_MCP_ROLLBACK_H
#define MCPD_MCP_ROLLBACK_H

#include <stdbool.h>

/* Nothing to set up yet; called once at startup for symmetry. */
void mcp_rollback_init(void);

/*
 * Snapshot the configuration, if no snapshot is held yet. Idempotent.
 *
 * [Must run BEFORE the first write / 必须在第一次写入之前] Measured the hard
 * way: taking the snapshot at `apply` time captured the configuration AFTER
 * `commit` had already written it to disk, so "restoring the previous
 * configuration" restored the very change it was meant to undo. A rollback that
 * silently returns the changed state is worse than no rollback, because it
 * reports success.
 * 实测踩出来的:在 `apply` 时才取快照,捕获到的是 `commit` **已经写盘之后**的状态,
 * 于是"恢复前一版配置"恢复的正是它本该撤销的那次变更。一个静默地恢复成"改动后"
 * 状态的回滚比没有回滚更糟,因为它会报告成功。
 *
 * Returns 0 when a snapshot is held (freshly taken or already there).
 * 返回 0 表示已有可用快照(刚取的或本来就有)。
 */
int mcp_rollback_snapshot(char *errbuf, unsigned int errlen);

/*
 * Start the confirmation window. Requires a snapshot; returns -1 if there is
 * none (that would mean nothing to roll back to).
 * 启动确认窗口。要求已有快照;没有则返回 -1(那意味着没有可回滚的目标)。
 */
int mcp_rollback_arm(int timeout_sec, char *errbuf, unsigned int errlen);

/* Cancel the timer and discard the snapshot: the change is kept. */
int mcp_rollback_confirm(void);

/* True while a rollback is pending (an apply has not been confirmed yet). */
bool mcp_rollback_pending(void);

/* Seconds left in the current window, or 0 when nothing is pending. */
int mcp_rollback_remaining(void);

/* Restore immediately, without waiting for the timer. Used by tests and by a
 * clean shutdown that must not leave the device half-applied. */
int mcp_rollback_now(void);

#endif /* MCPD_MCP_ROLLBACK_H */
