# luci-app-mcpd: LuCI pages for mcpd (rule editor, rule libraries, approvals)
# luci-app-mcpd: mcpd 的 LuCI 页面(规则编辑、规则库、审批队列)

include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-mcpd
PKG_VERSION:=0.1.0
PKG_RELEASE:=6
PKG_LICENSE:=MIT
PKG_MAINTAINER:=FeiGenb

LUCI_TITLE:=LuCI interface for mcpd
LUCI_DESCRIPTION:=Edit mcpd rule files and rule libraries, handle the approval queue, configure repository sync and check mcpd status.
LUCI_PKGARCH:=all
#
# [Dependency closure / 依赖闭包] Selecting the LuCI app in menuconfig must be
# enough: every runtime backend the pages call (rpcd's ucode builder, the ucode
# fs/log/uci/ubus/html modules, cgi-io, liblucihttp-ucode, plus mcpd and the
# default rule/hint package) is listed explicitly instead of relying on the
# builder to tick each one by hand.
# 在 menuconfig 里勾选本 LuCI 应用就应当足够:页面调用的全部运行期后端
# (rpcd 的 ucode 构建器、ucode 的 fs/log/uci/ubus/html 模块、cgi-io、
# liblucihttp-ucode,以及 mcpd 和默认规则/hint 包)都显式列出,不再依赖编译者
# 手动逐个勾选。
LUCI_DEPENDS:=+luci-base +mcpd +mcp-hints-core +rpcd +rpcd-mod-file \
	+rpcd-mod-luci +rpcd-mod-ucode +cgi-io +ucode +ucode-mod-fs \
	+ucode-mod-log +ucode-mod-uci +ucode-mod-ubus +ucode-mod-html \
	+liblucihttp-ucode

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
