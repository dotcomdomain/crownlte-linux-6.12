# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_FB_EXYNOS9810_DPU) += decon_abi.o exynos9810-dpu.o
exynos9810-dpu-y := decon_drv.o decon_hw.o dsim_cmd.o panel_bright.o panel_recovery.o dpu_power.o dpu_breadcrumb.o \
		      panel49/dimming.o panel49/panel_brt49.o
exynos9810-dpu-$(CONFIG_FB_EXYNOS9810_PANEL_MDNIE) += panel_mdnie.o
obj-$(CONFIG_FB_EXYNOS9810_PANEL_RO) += panel_ro.o
# the 4.9 dimming code (panel49/, Documentation/crownlte/sleep-2.md section 5)
CFLAGS_panel49/dimming.o += -DPANEL49_DIMMING
CFLAGS_panel49/panel_brt49.o += -DPANEL49_DIMMING
