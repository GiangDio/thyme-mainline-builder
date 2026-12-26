#!/usr/bin/env python3
import shutil

shutil.copyfile(
    "drivers/panel-j2s-mp-42-02-0a-dsc.c",
    "linux/drivers/gpu/drm/panel/panel-j2s-mp-42-02-0a-dsc.c",
)

# 1. Kconfig
kpath = "linux/drivers/gpu/drm/panel/Kconfig"
ktxt = open(kpath, "r", encoding="utf-8").read()
entry = (
    "config DRM_PANEL_CSOT_MP42020A\n"
    '\ttristate "CSOT MP42020A DSI panel (Xiaomi Mi 10S 0a)"\n'
    "\tdepends on OF && GPIOLIB\n"
    "\tdepends on DRM_MIPI_DSI\n"
    "\tdepends on BACKLIGHT_CLASS_DEVICE\n"
    "\thelp\n"
    "\t  Say Y here for CSOT 42_02_0a 2-slice 540px 10bpc DSC command-mode\n"
    "\t  OLED panel on Xiaomi Mi 10S (thyme).\n\n"
)
needle = "config DRM_PANEL_CSOT_MP42020B"
assert needle in ktxt, "Missing CSOT_MP42020B in Kconfig"
ktxt = ktxt.replace(needle, entry + needle, 1)
open(kpath, "w", encoding="utf-8").write(ktxt)

# 2. Makefile
mpath = "linux/drivers/gpu/drm/panel/Makefile"
mtxt = open(mpath, "r", encoding="utf-8").read()
mneedle = "obj-$(CONFIG_DRM_PANEL_CSOT_MP42020B)"
assert mneedle in mtxt, "Missing CSOT_MP42020B in Makefile"
mtxt = mtxt.replace(
    mneedle,
    "obj-$(CONFIG_DRM_PANEL_CSOT_MP42020A) += panel-j2s-mp-42-02-0a-dsc.o\n" + mneedle,
    1,
)
open(mpath, "w", encoding="utf-8").write(mtxt)

# 3. Switch sm8250-xiaomi-thyme.dts panel compatible from 0b to 0a
dpath = "linux/arch/arm64/boot/dts/qcom/sm8250-xiaomi-thyme.dts"
dtxt = open(dpath, "r", encoding="utf-8").read()
old_compat = 'compatible = "mdss,j2s-mp-42-02-0b-dsc";'
new_compat = 'compatible = "mdss,j2s-mp-42-02-0a-dsc";'
assert old_compat in dtxt, "Missing 0b compatible in sm8250-xiaomi-thyme.dts"
dtxt = dtxt.replace(old_compat, new_compat, 1)
open(dpath, "w", encoding="utf-8").write(dtxt)

print("Successfully applied panel-j2s-mp-42-02-0a-dsc driver and DTS patch.")
