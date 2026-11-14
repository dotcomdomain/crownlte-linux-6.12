# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_SENSORS_SSP_BBD_S1) += crownlte_shub_ssi.o crownlte_shub_selftest.o
shub-objs-$(CONFIG_SENSORS_SSP_BBD_S1) := crownlte_shub_ssi.o crownlte_shub_selftest.o
guard-mode-$(CONFIG_SENSORS_SSP_BBD_S1) := s1

# Stage S2: the 4.9 SSP/BBD built set (Documentation/crownlte/sensors-s2.md)
ssp-s2-objs := \
	bbdpl/bcm_gps_spi.o bbdpl/bcm_gps_regs.o bbdpl/bbd.o bbdpl/bbd_rpc_lh.o \
	ssp_dev.o ssp_i2c.o ssp_data.o ssp_sysfs.o ssp_firmware.o ssp_debug.o \
	ssp_dump.o sensors_core.o ssp_iio.o ssp_iio_ring.o ssp_sensorhub.o \
	ssp_misc.o ssp_bbd.o crownlte_shub_s2.o ssp_motorcallback.o \
	factory/mcu_bcm4774.o factory/thermistor.o factory/accel_lsm6dsl.o \
	factory/gyro_lsm6dsl.o factory/magnetic_common.o \
	factory/pressure_lps22h.o factory/light_tmg399x.o \
	factory/prox_autocal_ams.o factory/light_colorid.o
obj-$(CONFIG_SENSORS_SSP_BBD) += $(ssp-s2-objs)
shub-objs-$(CONFIG_SENSORS_SSP_BBD) := $(ssp-s2-objs)
guard-mode-$(CONFIG_SENSORS_SSP_BBD) := s2

# The exact 4.9 crownlte define set (4.9 out/.config), minus what S2/S3
# leave out: MOBEAM (barcode IR LED; no consumer in the Lineage vendor or
# system image, sensors-s3.md), MUIC_NOTIFIER, SEC_DEBUG, BATTERY_SAMSUNG_V2
# (S3: the overheat notify goes to the read-only battery monitor instead).
# S3 adds SSP_MOTOR_CALLBACK (haptics -> hub, ssp_motorcallback.c).
# ANDROID_VERSION as the 4.9 build (Makefile:496).
ssp-defines := SENSORS_SSP SENSORS_SSP_LSM6DSL SENSORS_SSP_MAGNETIC_COMMON \
	SENSORS_SSP_AK09918 SENSORS_SSP_LPS22H SENSORS_SSP_SENSORHUB \
	SENSORS_SSP_TMD4906 SENSORS_SSP_PROX_AUTOCAL_AMS \
	SENSORS_SSP_LIGHT_REPORT_LUX SENSORS_SSP_LIGHT_MAX_GAIN_2BYTE \
	SENSORS_SSP_LIGHT_COLORID SENSORS_SSP_IRDATA_FOR_CAMERA \
	SENSORS_SSP_INTERRUPT_GYRO_SENSOR SENSORS_SSP_HIFI_BATCHING \
	SENSORS_SSP_CROWN SENSORS_SSP_THERMISTOR SENSORS_MULTIPLE_GLASS_TYPE \
	SSP_SUPPORT_MAGNETIC_OVERFLOW SENSORS_SYSFS BCM_GPS_SPI_DRIVER \
	SSP_MOTOR_CALLBACK
ifdef CONFIG_SENSORS_SSP_BBD
ccflags-y += $(addprefix -DCONFIG_,$(ssp-defines)) -DANDROID_VERSION=990000
ccflags-y += -include $(src)/ssp_compat_612.h -I$(src)
endif

# Hard guard G1 (sensors-s1.md / sensors-s2.md): no hub firmware update
# symbol in drivers/sensorhub (S1 additionally: no char device, no patch).
# Runs on every build before the hub objects; a hit fails the build.
quiet_cmd_shub_guard = GUARD   drivers/sensorhub ($(guard-mode-y))
      cmd_shub_guard = $(CONFIG_SHELL) $(srctree)/scripts/crownlte-shub-guard.sh \
			$(guard-mode-y) $(srctree)/drivers/sensorhub && touch $@

$(obj)/shub-guard.stamp: FORCE
	$(call cmd,shub_guard)

$(addprefix $(obj)/,$(shub-objs-y)): | $(obj)/shub-guard.stamp
