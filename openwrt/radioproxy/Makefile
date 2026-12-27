#
# Copyright (C) 2026 Rob White <rob@blue-wave.net>
#
# This is free software, licensed under the GNU General Public License v2.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=radioproxy
PKG_VERSION:=1.0.0_beta
PKG_RELEASE:=1

PKG_SOURCE:=$(PKG_NAME)-$(PKG_VERSION).tar.gz
PKG_SOURCE_URL:=https://codeload.github.com/openNDS/radioproxy/tar.gz/v$(PKG_VERSION)?
PKG_HASH:=skip

PKG_MAINTAINER:=Rob White <rob@blue-wave.net>
PKG_LICENSE:=GPL-2.0-only
PKG_LICENSE_FILES:=LICENSE

include $(INCLUDE_DIR)/package.mk
include $(INCLUDE_DIR)/cmake.mk

define Package/radioproxy
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Radio stream proxy: one upstream stream fanned out to many local listeners
  URL:=https://github.com/openNDS/radioproxy
  USERID:=radioproxy=469:radioproxy=469
  DEPENDS:=+libubox +libubus +libuci +libblobmsg-json +libmicrohttpd-no-ssl +libcurl +ca-bundle
endef

define Package/radioproxy/description
  radioproxy pulls each live internet radio stream once from its upstream
  and fans it out to every local listener, with on-demand upstream start,
  idle timeout, ICY metadata stripping, /status JSON, ubus, and an embedded
  web player.
endef

CMAKE_OPTIONS += -DBUILD_DAEMON=ON -DBUILD_TESTS=OFF
CMAKE_OPTIONS += -DRADIOPROXY_PACKAGE_VERSION=$(PKG_VERSION)-r$(PKG_RELEASE)

define Package/radioproxy/conffiles
/etc/config/radioproxy
endef

define Package/radioproxy/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/radioproxy $(1)/usr/sbin/radioproxy
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_DATA) ./files/radioproxy.config $(1)/etc/config/radioproxy
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/radioproxy.init $(1)/etc/init.d/radioproxy
	$(INSTALL_DIR) $(1)/usr/share/acl.d
	$(INSTALL_DATA) ./files/radioproxy_acl.json $(1)/usr/share/acl.d/radioproxy.json
	$(INSTALL_DIR) $(1)/usr/share/radioproxy/www
	$(CP) $(PKG_BUILD_DIR)/www/* $(1)/usr/share/radioproxy/www/
endef

define Package/radioproxy/postinst
#!/bin/sh
if [ -z "$${IPKG_INSTROOT}" ]; then
	ubusd_pid=$$(pidof ubusd)
	if [ -n "$$ubusd_pid" ]; then
		kill -HUP $$ubusd_pid
	fi
	if [ "$${PKG_UPGRADE}" = "1" ] && /etc/init.d/radioproxy running; then
		/etc/init.d/radioproxy restart
	fi
fi
endef

$(eval $(call BuildPackage,radioproxy))
