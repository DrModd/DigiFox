################################################################################
#
# scream — Scream network audio receiver (ALSA output only)
#
################################################################################

SCREAM_VERSION = d789743c248b11d1df7e5ecc546b1bc60b90cd91
SCREAM_SITE = $(call github,duncanthrax,scream,$(SCREAM_VERSION))
SCREAM_LICENSE = MS-PL
SCREAM_LICENSE_FILES = LICENSE
SCREAM_SUBDIR = Receivers/unix
SCREAM_DEPENDENCIES = alsa-lib host-pkgconf
SCREAM_CONF_OPTS = \
	-DALSA_ENABLE=ON \
	-DPULSEAUDIO_ENABLE=OFF \
	-DJACK_ENABLE=OFF \
	-DPCAP_ENABLE=OFF \
	-DSNDIO_ENABLE=OFF

define SCREAM_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(SCREAM_BUILDDIR)/scream $(TARGET_DIR)/usr/bin/scream
endef

$(eval $(cmake-package))
