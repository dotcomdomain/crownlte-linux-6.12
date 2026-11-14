# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_SENSORS_SSP_BBD_S1) += crownlte_shub_ssi.o crownlte_shub_selftest.o

# Hard guard G1 (Documentation/crownlte/sensors-s1.md): no hub firmware
# update symbol, no character device and no RAM patch in drivers/sensorhub.
# Runs on every build before these objects; a hit fails the build.
quiet_cmd_shub_guard = GUARD   drivers/sensorhub (S1)
      cmd_shub_guard = $(CONFIG_SHELL) $(srctree)/scripts/crownlte-shub-guard.sh \
			s1 $(srctree)/drivers/sensorhub && touch $@

$(obj)/shub-guard.stamp: FORCE
	$(call cmd,shub_guard)

$(obj)/crownlte_shub_ssi.o $(obj)/crownlte_shub_selftest.o: | $(obj)/shub-guard.stamp
