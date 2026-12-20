#
# mcp-hints-core - OpenWrt package providing the shipped hints and ACL set
#
# [Design / 设计] Follows the BusyBox pattern: a `config` section generates a
# secondary menu in menuconfig, one bool per optional hint set. The install
# section then copies only what was selected. Users can deselect anything they
# do not run, and third parties can ship mcp-hints-<something> packages the same
# way -- extensibility by data, not by code.
# 参照 BusyBox 模式:config 段在 menuconfig 里生成次级菜单,每个可选 hint 集合
# 一个 bool;install 段只拷贝被选中的。用户可以取消任何自己用不到的部分,第三方
# 也能以同样方式发布 mcp-hints-<某物> 包 —— 靠数据扩展,不靠改代码。
#
# [Security note / 安全说明] The ACL files in acl/core are the safety floor and
# are ALWAYS installed, never gated behind a menu option. A user who could
# deselect the deny rules would be one checkbox away from an open router.
# acl/core 下的 ACL 是安全底线,**总是**安装,绝不受菜单项控制。能被取消勾选
# 的 deny 规则,意味着离"路由器洞开"只差一个复选框。
#
include $(TOPDIR)/rules.mk

PKG_NAME:=mcp-hints-core
PKG_VERSION:=0.1.0
PKG_RELEASE:=3

PKG_LICENSE:=MIT
PKG_MAINTAINER:=mcpd contributors

include $(INCLUDE_DIR)/package.mk

define Package/mcp-hints-core
  SECTION:=utils
  CATEGORY:=Utilities
  SUBMENU:=MCP
  TITLE:=Core hints and ACL rules for mcpd
  DEPENDS:=+mcpd
  URL:=https://github.com/FeiGenb/openwrt-shellmcp
endef

define Package/mcp-hints-core/description
 The pre-integrated hint and ACL set shipped with mcpd. Hints give ubus
 objects and methods human- and AI-readable meaning; ACL files decide what
 an AI client is actually allowed to do. Select only the hint sets that
 match the packages installed on your device.
endef

define Package/mcp-hints-core/config
	menu "MCP core hints"
		config MCP_HINTS_NETWORK
			bool "Network hints (network.interface.*)"
			default y
		config MCP_HINTS_WIRELESS
			bool "Wireless hints (hostapd / iwinfo)"
			default y
		config MCP_HINTS_FIREWALL
			bool "Firewall hints (fwl4 / nftables)"
			default y
		config MCP_HINTS_DHCP
			bool "DHCP and DNS hints (dnsmasq / odhcpd)"
			default y
		config MCP_HINTS_PON
			bool "PON / Airoha NPU hints (network.device, luci.airoha_npu)"
			default y
	endmenu
endef

# [必须显式覆盖 / Mandatory override] This is a pure data package: there is no
# source to compile. Without this, OpenWrt's DEFAULT Build/Compile runs `make`
# inside an empty $(PKG_BUILD_DIR) and the build dies with
#   "No targets specified and no makefile found.  Stop."
# That failure is invisible to a plain cross-gcc build, which is exactly why it
# survived until the package was first built by the real build system.
# 这是纯数据包,没有源码可编译。不显式覆盖的话,OpenWrt **默认**的 Build/Compile
# 会在空的 $(PKG_BUILD_DIR) 里执行 make,构建以
#   "No targets specified and no makefile found.  Stop."
# 失败。这个失败在裸交叉 gcc 构建下完全不可见 —— 所以它一直活到包第一次被真正的
# 构建系统处理才暴露。
define Build/Compile
	true
endef

define Package/mcp-hints-core/install
	$(INSTALL_DIR) $(1)/usr/share/mcp/hints/core

	$(if $(CONFIG_MCP_HINTS_NETWORK),$(INSTALL_DATA) ./files/hints/core/network.json $(1)/usr/share/mcp/hints/core/,)
	$(if $(CONFIG_MCP_HINTS_WIRELESS),$(INSTALL_DATA) ./files/hints/core/wireless.json $(1)/usr/share/mcp/hints/core/,)
	$(if $(CONFIG_MCP_HINTS_FIREWALL),$(INSTALL_DATA) ./files/hints/core/firewall.json $(1)/usr/share/mcp/hints/core/,)
	$(if $(CONFIG_MCP_HINTS_DHCP),$(INSTALL_DATA) ./files/hints/core/dhcp.json $(1)/usr/share/mcp/hints/core/,)
	$(if $(CONFIG_MCP_HINTS_PON),$(INSTALL_DATA) ./files/hints/core/pon.json $(1)/usr/share/mcp/hints/core/,)
	$(if $(CONFIG_MCP_HINTS_PON),$(INSTALL_DATA) ./files/hints/core/airoha-npu.json $(1)/usr/share/mcp/hints/core/,)

	# Unconditional: the safety floor is not a preference.
	# 无条件安装:安全底线不是偏好项。
	$(INSTALL_DIR) $(1)/usr/share/mcp/acl/core
	$(INSTALL_DATA) ./files/acl/core/*.acl $(1)/usr/share/mcp/acl/core/
endef

define Package/mcp-hints-core/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || { ubus call mcpd reload >/dev/null 2>&1 || true; }
exit 0
endef

define Package/mcp-hints-core/prerm
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || { ubus call mcpd reload >/dev/null 2>&1 || true; }
exit 0
endef

$(eval $(call BuildPackage,mcp-hints-core))
