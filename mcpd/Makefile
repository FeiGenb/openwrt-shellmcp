#
# mcpd - OpenWrt package
#
# [Design / 设计] Self-contained source: Build/Prepare copies ./src into the
# build dir rather than cloning from git. Development then needs no push-to-test
# round trip, and building does not depend on network reachability. Git remains
# the version authority, not a build input.
# 源码内嵌:Build/Prepare 把 ./src 拷进构建目录,而不是从 git clone。这样开发
# 无需"改一行推一次"的往返,构建也不依赖网络可达性。git 是版本权威,不是构建输入。
#
# [Linking / 链接] Dynamic against libubus. uci is reached through rpcd's ubus
# object rather than by linking libuci directly, so libuci is no longer a build
# or runtime dependency of this package (rpcd is).
# 动态链接 libubus。uci 通过 rpcd 的 ubus 对象访问,不再直接链接 libuci,因此
# libuci 不再是本包的构建或运行时依赖(rpcd 是)。
#
# The upstream packages install
# only shared libraries (no libubus.a / libuci.a exists in staging), these are
# base-system libraries, and `ubus call mcpd reload` requires linking libubus
# anyway. What is preserved is the real invariant: no runtime dependency outside
# the base system.
# 动态链接 libubus/libuci。上游包只安装共享库(staging 里根本不存在 libubus.a /
# libuci.a),它们属于基础系统,而且 `ubus call mcpd reload` 本来就必须链接
# libubus。真正被保留的不变量是:不引入基础系统之外的运行时依赖。
#
include $(TOPDIR)/rules.mk

PKG_NAME:=mcpd
PKG_VERSION:=0.1.0
PKG_RELEASE:=7

PKG_LICENSE:=MIT
PKG_MAINTAINER:=mcpd contributors

include $(INCLUDE_DIR)/package.mk

define Package/mcpd
  SECTION:=utils
  CATEGORY:=Utilities
  SUBMENU:=MCP
  TITLE:=MCP server exposing ubus and uci to AI clients
  DEPENDS:=+libubox +libubus +libjson-c +libblobmsg-json +rpcd +uclient-fetch
  URL:=https://github.com/FeiGenb/openwrt-shellmcp
endef

define Package/mcpd/description
 mcpd is a generic MCP (Model Context Protocol) shell for OpenWrt.
 Rather than asking every package to grow MCP support, mcpd exposes the
 native ubus and uci facilities to AI clients, so any package that
 registers a ubus object becomes discoverable and callable automatically.
 Authorization is decided solely by the ACL files under /usr/share/mcp/acl;
 hints under /usr/share/mcp/hints only affect how the AI understands a
 method. Both are reloaded at runtime without restarting the process.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) \
		-Wall -Wextra \
		-o $(PKG_BUILD_DIR)/mcpd \
		$(PKG_BUILD_DIR)/*.c \
		$(TARGET_LDFLAGS) \
		-lubus -lblobmsg_json -lubox -ljson-c
	$(TARGET_CROSS)strip --strip-unneeded $(PKG_BUILD_DIR)/mcpd
endef

define Package/mcpd/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/mcpd $(1)/usr/sbin/mcpd
	# Operator-side rule-library installer. Deliberately not an MCP tool:
	# installing a library writes under acl/auto/, which an AI client must not
	# be able to write by itself.
	# 运维侧的规则库安装器。刻意不做成 MCP 工具:安装规则库会写 acl/auto/,
	# 而 AI 客户端不能自己写这个目录。
	$(INSTALL_BIN) ./files/mcp-acl-import $(1)/usr/sbin/mcp-acl-import
	# Operator-side library sync (download + validate + apply). Kept out of
	# the MCP tool surface for the same reason as mcp-acl-import.
	# 运维侧的规则库同步器(下载 + 校验 + 应用);与 mcp-acl-import 同理,
	# 刻意不进 MCP 工具面。
	$(INSTALL_BIN) ./files/mcp-sync $(1)/usr/sbin/mcp-sync
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/mcpd-sync.init $(1)/etc/init.d/mcpd-sync
	$(INSTALL_DIR) $(1)/etc/mcpd/sync.d
	chmod 700 $(1)/etc/mcpd/sync.d
	$(INSTALL_CONF) ./files/mcpd-sync.conf $(1)/etc/mcpd/sync.conf
	$(INSTALL_CONF) ./files/mcpd-sync.d.README $(1)/etc/mcpd/sync.d/README

	# The four watched directories must exist, otherwise a hot reload of a
	# freshly installed system would have nothing to watch. They need not be
	# populated: an empty ACL means "deny everything", which is the correct
	# fail-closed default.
	# 四个被监听的目录必须存在,否则全新安装的系统上热重载没有东西可听。
	# 它们不必有内容:空 ACL 表示"全部拒绝",这正是正确的失败关闭默认值。
	$(INSTALL_DIR) $(1)/usr/share/mcp/hints/core
	$(INSTALL_DIR) $(1)/usr/share/mcp/hints/auto
	$(INSTALL_DIR) $(1)/usr/share/mcp/acl/core
	$(INSTALL_DIR) $(1)/usr/share/mcp/acl/auto

	# Staging directory for AI-proposed rules. Nothing watches it: that is the
	# point -- a proposal has no effect until a human moves the file into auto/.
	# AI 提议规则的暂存目录。没有任何监听者 —— 这正是关键:提议在人把文件移入
	# auto/ 之前不产生任何效果。
	$(INSTALL_DIR) $(1)/usr/share/mcp/acl/pending

	# Plugin tool declarations. Created empty: a plugin package ships its own
	# file, and mcpd reloads the directory without a restart.
	# 插件工具声明。这里只建空目录:插件包自带文件,mcpd 无需重启即可重载该目录。
	$(INSTALL_DIR) $(1)/usr/share/mcp/plugins
endef

define Package/mcpd/conffiles
/etc/mcpd/sync.conf
/etc/mcpd/sync.d/README
endef

# Installing or removing hint/ACL packages must take effect immediately, which is
# exactly what the reload method is for. The reload is harmless when mcpd is not
# running.
# 安装或卸载 hint/ACL 包必须立即生效,这正是 reload 方法的用途。mcpd 没在跑时
# 这次调用无害。
define Package/mcpd/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	chmod 700 /etc/mcpd/sync.d >/dev/null 2>&1 || true
	ubus call mcpd reload >/dev/null 2>&1 || true
	/etc/init.d/mcpd-sync enable >/dev/null 2>&1 || true
	/etc/init.d/mcpd-sync start >/dev/null 2>&1 || true
}
exit 0
endef

define Package/mcpd/prerm
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	/etc/init.d/mcpd-sync stop >/dev/null 2>&1 || true
	/etc/init.d/mcpd-sync disable >/dev/null 2>&1 || true
	ubus call mcpd reload >/dev/null 2>&1 || true
}
exit 0
endef

$(eval $(call BuildPackage,mcpd))
