include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk
PKG_NAME:=lcd-gpio
PKG_VERSION:=1.0
PKG_RELEASE:=1
include $(INCLUDE_DIR)/package.mk
define KernelPackage/lcd-gpio
  SUBMENU:=Other modules
  TITLE:=LCD GPIO mmap for ILI9340X
  FILES:=$(PKG_BUILD_DIR)/lcd_gpio.ko
  AUTOLOAD:=$(call AutoLoad,90,lcd_gpio)
endef
define Build/Compile
	$(KERNEL_MAKE) M=$(PKG_BUILD_DIR) modules
endef
$(eval $(call KernelPackage,lcd-gpio))
