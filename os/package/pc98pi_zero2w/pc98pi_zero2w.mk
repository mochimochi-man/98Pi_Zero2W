################################################################################
# 98Pi Zero2W - built from the tree this external tree is part of
################################################################################
PC98PI_ZERO2W_VERSION = 1.3.0
PC98PI_ZERO2W_SITE = $(BR2_EXTERNAL_PC98PI_ZERO2W_PATH)/..
PC98PI_ZERO2W_SITE_METHOD = local
PC98PI_ZERO2W_LICENSE = MIT
PC98PI_ZERO2W_CONF_OPTS = -DCMAKE_BUILD_TYPE=Release -DPC98_LOG=$(if $(BR2_PACKAGE_PC98PI_ZERO2W_LOG),ON,OFF)
PC98PI_ZERO2W_DEPENDENCIES = host-pkgconf alsa-lib libdrm
# the source tree holds this external tree and the build places: leave them out of the copy
PC98PI_ZERO2W_OVERRIDE_SRCDIR_RSYNC_EXCLUSIONS = --exclude os --exclude build --exclude 'build_*' --exclude .git

define PC98PI_ZERO2W_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/98pi_zero2w $(TARGET_DIR)/usr/bin/98pi_zero2w
	$(INSTALL) -D -m 0755 $(@D)/pc98run $(TARGET_DIR)/usr/bin/pc98run
endef

$(eval $(cmake-package))
