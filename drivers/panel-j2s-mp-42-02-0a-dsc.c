// SPDX-License-Identifier: GPL-2.0-only
/*
 * DRM panel driver for Xiaomi Mi 10S (thyme) 42_02_0a OLED DSC command-mode panel
 * (qcom,mdss_dsi_j2s_mp_42_02_0a_dsc_cmd).
 *
 * Combines the exact 59-command init sequence from stock MIUI 12.5.7 DTBO (entry 8)
 * with the proven mainline SM8250 CSOT 59-packet DSC bring-up parameters:
 *   - DSC enable + PPS sent BEFORE the 59-packet on-sequence
 *   - Default 8 bpc / 8 bpp (0x93 0x89...) + dsc_slice_per_pkt = 1 (matching
 *     msm dsi_host STREAM0_SLICE_WIDTH = 540 and avoiding 10bpc 0b-only RC fixup)
 *   - Runtime module parameters (use_10bpc, slice_per_pkt, pps_after_on, prefer_90hz,
 *     bl_4byte) + sysfs repower/dcs_read hooks for zero-rebuild tuning.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_crtc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct j2s_mp_42_02_0a_dsc {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct regulator_bulk_data *supplies;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *disprate_gpio;
	struct drm_connector *connector;
	struct mutex lock;
	bool prepared;
	u16 brightness;
};

static bool prefer_90hz = true;
module_param(prefer_90hz, bool, 0644);
MODULE_PARM_DESC(prefer_90hz, "Mark 90 Hz mode as preferred instead of 60 Hz (default true)");

static bool use_10bpc;
module_param(use_10bpc, bool, 0444);
MODULE_PARM_DESC(use_10bpc, "Use 10 bpc DSC (0x93 0xab) instead of proven 8 bpc (0x93 0x89)");

static unsigned int slice_per_pkt = 1;
module_param(slice_per_pkt, uint, 0444);
MODULE_PARM_DESC(slice_per_pkt, "DSC slices per DSI packet (default 1; 2 for all-in-one)");

static bool pps_after_on;
module_param(pps_after_on, bool, 0644);
MODULE_PARM_DESC(pps_after_on, "Send DSC PPS after on-sequence instead of before");

static bool bl_4byte;
module_param(bl_4byte, bool, 0644);
MODULE_PARM_DESC(bl_4byte, "Send 4-byte 0x51 payload [hi lo 00 00] instead of 2-byte [hi lo]");

static const struct regulator_bulk_data j2s_mp_42_02_0a_dsc_supplies[] = {
	{ .supply = "vddio" },
	{ .supply = "vci" },
};

static inline struct j2s_mp_42_02_0a_dsc *
to_j2s_mp_42_02_0a_dsc(struct drm_panel *panel)
{
	return container_of(panel, struct j2s_mp_42_02_0a_dsc, panel);
}

static int j2s_mp_42_02_0a_write_bl(struct mipi_dsi_device *dsi, u16 brightness)
{
	if (brightness > 2047)
		brightness = 2047;

	if (bl_4byte) {
		u8 payload[4] = {
			(brightness >> 8) & 0xff,
			brightness & 0xff,
			0x00,
			0x00,
		};
		ssize_t err = mipi_dsi_dcs_write(dsi,
						 MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
						 payload, sizeof(payload));
		return err < 0 ? err : 0;
	}

	return mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
}

static void j2s_mp_42_02_0a_dsc_reset(struct j2s_mp_42_02_0a_dsc *ctx)
{
	/* Stock DTBO reset sequence: HIGH 1ms, LOW 1ms, HIGH 10ms (GPIO_ACTIVE_LOW) */
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static bool j2s_mp_42_02_0a_is_90hz(struct j2s_mp_42_02_0a_dsc *ctx)
{
	struct drm_connector_state *cstate = ctx->connector ?
		ctx->connector->state : NULL;
	struct drm_crtc_state *crstate = (cstate && cstate->crtc) ?
		cstate->crtc->state : NULL;
	bool is_90 = prefer_90hz;

	if (crstate && crstate->adjusted_mode.vtotal) {
		int req = drm_mode_vrefresh(&crstate->mode);
		int adj = drm_mode_vrefresh(&crstate->adjusted_mode);

		is_90 = adj >= 90;
		dev_info(&ctx->dsi->dev,
			 "thyme-panel-0a: requested \"%s\"=%dHz adjusted \"%s\"=%dHz -> %s\n",
			 crstate->mode.name, req,
			 crstate->adjusted_mode.name, adj,
			 is_90 ? "90Hz (2f=04,26=02)" : "60Hz (2f=01,26=01)");
	} else {
		dev_info(&ctx->dsi->dev,
			 "thyme-panel-0a: no crtc state, assume %s\n",
			 is_90 ? "90Hz" : "60Hz");
	}

	return is_90;
}

static int j2s_mp_42_02_0a_send_pps(struct j2s_mp_42_02_0a_dsc *ctx)
{
	struct drm_dsc_picture_parameter_set pps;
	int ret;

	ret = mipi_dsi_compression_mode(ctx->dsi, true);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "Failed to enable compression mode: %d\n", ret);
		return ret;
	}

	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
	ret = mipi_dsi_picture_parameter_set(ctx->dsi, &pps);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "Failed to transmit PPS: %d\n", ret);
		return ret;
	}

	return 0;
}

static int j2s_mp_42_02_0a_dsc_on(struct j2s_mp_42_02_0a_dsc *ctx, bool is_90hz)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	/* Exact 59-command init sequence from stock MIUI 12.5.7 DTBO entry 8 (j2s_mp_42_02_0a_dsc_cmd) */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x10);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd4, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc0, 0x33);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x58, 0x00, 0x08, 0x08);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xca, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc6, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xd2, 0x00, 0x12, 0x61, 0x25, 0x43, 0x07);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8, 0x48, 0x48, 0x48, 0x48);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xcd, 0x05, 0x61);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb3, 0x88, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x04, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb7, 0x04, 0x00, 0x00, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb8, 0x04, 0x00, 0x00, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0xaa, 0x55, 0xa5, 0x81);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x0d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf3, 0xab);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfd, 0x00, 0xda);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0xaa, 0x55, 0xa5, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x0a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfc, 0x02);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x6f, 0x36);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf6, 0x42);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x55, 0xaa, 0x52, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x3b, 0x00, 0x0c, 0x00, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x90, 0x01);

	/* DSC 1.1 540x12 2-slice parameters: 0x89 (8bpc, proven) or 0xab (10bpc) */
	if (use_10bpc) {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93,
					     0xab, 0x28, 0x00, 0x0c, 0x02, 0x00,
					     0x02, 0x0e, 0x01, 0x1f, 0x00, 0x07,
					     0x08, 0xbb, 0x08, 0x7a, 0x10, 0xf0);
	} else {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x93,
					     0x89, 0x28, 0x00, 0x0c, 0x02, 0x00,
					     0x02, 0x0e, 0x01, 0x1f, 0x00, 0x07,
					     0x08, 0xbb, 0x08, 0x7a, 0x10, 0xf0);
	}

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x03, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_MEMORY_START);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x51, 0x00, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_set_column_address_multi(&dsi_ctx, 0x0000, 0x0437);
	mipi_dsi_dcs_set_page_address_multi(&dsi_ctx, 0x0000, 0x0923);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00);

	if (is_90hz) {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4,
					     0x98, 0x88, 0x88, 0x77, 0x66, 0x55,
					     0x44, 0x00, 0x00, 0x00, 0x60, 0xb8,
					     0xb8, 0xb8, 0xb8, 0xb8, 0xc8, 0xc8,
					     0xd8, 0xd8, 0xe8, 0xe8, 0xf8, 0xf8,
					     0x48, 0x48, 0x48, 0x48, 0x0a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2f, 0x04);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x26, 0x02);
	} else {
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb4,
					     0xcb, 0xbb, 0xbb, 0xaa, 0x99, 0x77,
					     0x66, 0x00, 0x00, 0x00, 0xb4, 0xd0,
					     0xd0, 0xd0, 0xd0, 0xd0, 0x86, 0x86,
					     0x3c, 0x3c, 0xf2, 0xf2, 0xa8, 0xa8,
					     0x36, 0x36, 0x36, 0x36, 0x0a);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x2f, 0x01);
		mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x26, 0x01);
	}

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xf0, 0x55, 0xaa, 0x52, 0x08, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb5, 0x84);

	return dsi_ctx.accum_err;
}

static int j2s_mp_42_02_0a_dsc_off(struct j2s_mp_42_02_0a_dsc *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	j2s_mp_42_02_0a_write_bl(ctx->dsi, 0);
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int j2s_mp_42_02_0a_dsc_prepare(struct drm_panel *panel)
{
	struct j2s_mp_42_02_0a_dsc *ctx = to_j2s_mp_42_02_0a_dsc(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	mutex_lock(&ctx->lock);
	if (ctx->prepared) {
		ret = 0;
		goto unlock;
	}

	ret = regulator_bulk_enable(ARRAY_SIZE(j2s_mp_42_02_0a_dsc_supplies),
				    ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		goto unlock;
	}

	j2s_mp_42_02_0a_dsc_reset(ctx);

	if (!pps_after_on) {
		ret = j2s_mp_42_02_0a_send_pps(ctx);
		if (ret < 0)
			goto power_off;
	}

	ret = j2s_mp_42_02_0a_dsc_on(ctx, j2s_mp_42_02_0a_is_90hz(ctx));
	if (ret < 0) {
		dev_err(dev, "Failed to initialize 0a panel: %d\n", ret);
		goto power_off;
	}

	if (pps_after_on) {
		ret = j2s_mp_42_02_0a_send_pps(ctx);
		if (ret < 0)
			goto power_off;
	}

	if (ctx->disprate_gpio) {
		msleep(20);
		gpiod_set_value_cansleep(ctx->disprate_gpio, 1);
	}

	msleep(20);
	ctx->prepared = true;
	ret = 0;
	goto unlock;

power_off:
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	if (ctx->disprate_gpio)
		gpiod_set_value_cansleep(ctx->disprate_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(j2s_mp_42_02_0a_dsc_supplies),
			       ctx->supplies);
unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

static int j2s_mp_42_02_0a_dsc_disable(struct drm_panel *panel)
{
	struct j2s_mp_42_02_0a_dsc *ctx = to_j2s_mp_42_02_0a_dsc(panel);

	mutex_lock(&ctx->lock);
	if (ctx->prepared) {
		j2s_mp_42_02_0a_write_bl(ctx->dsi, 0);
		ctx->brightness = 0;
	}
	mutex_unlock(&ctx->lock);
	return 0;
}

static int j2s_mp_42_02_0a_dsc_unprepare(struct drm_panel *panel)
{
	struct j2s_mp_42_02_0a_dsc *ctx = to_j2s_mp_42_02_0a_dsc(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared)
		goto unlock;

	ctx->prepared = false;
	ret = j2s_mp_42_02_0a_dsc_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize 0a panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	if (ctx->disprate_gpio)
		gpiod_set_value_cansleep(ctx->disprate_gpio, 0);
	regulator_bulk_disable(ARRAY_SIZE(j2s_mp_42_02_0a_dsc_supplies),
			       ctx->supplies);
	ctx->brightness = 0;

unlock:
	mutex_unlock(&ctx->lock);
	return 0;
}

/* 60 Hz (timing@0): hfp16/hpw8/hbp8 (1112), vfp600/vpw32/vbp560 (3532) */
static const struct drm_display_mode j2s_mp_42_02_0a_dsc_mode_60 = {
	.clock = 1112 * 3532 * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 16,
	.hsync_end = 1080 + 16 + 8,
	.htotal = 1080 + 16 + 8 + 8,
	.vdisplay = 2340,
	.vsync_start = 2340 + 600,
	.vsync_end = 2340 + 600 + 32,
	.vtotal = 2340 + 600 + 32 + 560,
	.width_mm = 71,
	.height_mm = 154,
	.type = DRM_MODE_TYPE_DRIVER,
};

/* 90 Hz (timing@1): hfp16/hpw8/hbp8 (1112), vfp4/vpw4/vbp8 (2356) */
static const struct drm_display_mode j2s_mp_42_02_0a_dsc_mode_90 = {
	.clock = 1112 * 2356 * 90 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 16,
	.hsync_end = 1080 + 16 + 8,
	.htotal = 1080 + 16 + 8 + 8,
	.vdisplay = 2340,
	.vsync_start = 2340 + 4,
	.vsync_end = 2340 + 4 + 4,
	.vtotal = 2340 + 4 + 4 + 8,
	.width_mm = 71,
	.height_mm = 154,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int j2s_mp_42_02_0a_dsc_get_modes(struct drm_panel *panel,
					 struct drm_connector *connector)
{
	struct j2s_mp_42_02_0a_dsc *ctx = to_j2s_mp_42_02_0a_dsc(panel);
	const struct drm_display_mode *modes[2];
	int i;

	if (prefer_90hz) {
		modes[0] = &j2s_mp_42_02_0a_dsc_mode_90;
		modes[1] = &j2s_mp_42_02_0a_dsc_mode_60;
	} else {
		modes[0] = &j2s_mp_42_02_0a_dsc_mode_60;
		modes[1] = &j2s_mp_42_02_0a_dsc_mode_90;
	}

	ctx->connector = connector;

	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, modes[i]);
		if (!mode)
			return i;
		if (i == 0)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
	}

	connector->display_info.width_mm = 71;
	connector->display_info.height_mm = 154;

	return ARRAY_SIZE(modes);
}

static const struct drm_panel_funcs j2s_mp_42_02_0a_dsc_panel_funcs = {
	.prepare = j2s_mp_42_02_0a_dsc_prepare,
	.disable = j2s_mp_42_02_0a_dsc_disable,
	.unprepare = j2s_mp_42_02_0a_dsc_unprepare,
	.get_modes = j2s_mp_42_02_0a_dsc_get_modes,
};

static int j2s_mp_42_02_0a_dsc_bl_update_status(struct backlight_device *bl)
{
	struct j2s_mp_42_02_0a_dsc *ctx = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared)
		goto unlock;

	ret = j2s_mp_42_02_0a_write_bl(ctx->dsi, brightness);
	if (!ret)
		ctx->brightness = brightness;
	else
		dev_err(&ctx->dsi->dev, "thyme-panel-0a: bl=%u failed: %d\n",
			brightness, ret);

unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

static int j2s_mp_42_02_0a_dsc_bl_get_brightness(struct backlight_device *bl)
{
	struct j2s_mp_42_02_0a_dsc *ctx = bl_get_data(bl);
	u16 brightness;

	mutex_lock(&ctx->lock);
	brightness = ctx->brightness;
	mutex_unlock(&ctx->lock);
	return brightness;
}

static const struct backlight_ops j2s_mp_42_02_0a_dsc_bl_ops = {
	.update_status = j2s_mp_42_02_0a_dsc_bl_update_status,
	.get_brightness = j2s_mp_42_02_0a_dsc_bl_get_brightness,
};

static ssize_t repower_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(dev);
	struct j2s_mp_42_02_0a_dsc *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	mutex_lock(&ctx->lock);
	if (!ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return -ENODEV;
	}
	ret = j2s_mp_42_02_0a_dsc_on(ctx, j2s_mp_42_02_0a_is_90hz(ctx));
	if (!ret && ctx->brightness)
		j2s_mp_42_02_0a_write_bl(ctx->dsi, ctx->brightness);
	mutex_unlock(&ctx->lock);
	dev_info(dev, "thyme-panel-0a: repower -> %d\n", ret);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(repower);

static struct backlight_device *
j2s_mp_42_02_0a_dsc_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 300,
		.max_brightness = 2047,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev,
					      mipi_dsi_get_drvdata(dsi),
					      &j2s_mp_42_02_0a_dsc_bl_ops, &props);
}

static int j2s_mp_42_02_0a_dsc_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct j2s_mp_42_02_0a_dsc *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct j2s_mp_42_02_0a_dsc, panel,
				   &j2s_mp_42_02_0a_dsc_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	mutex_init(&ctx->lock);

	ret = devm_regulator_bulk_get_const(dev,
					    ARRAY_SIZE(j2s_mp_42_02_0a_dsc_supplies),
					    j2s_mp_42_02_0a_dsc_supplies,
					    &ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to get regulators: %d\n", ret);
		return ret;
	}

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->disprate_gpio = devm_gpiod_get_optional(dev, "disprate", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->disprate_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->disprate_gpio),
				     "Failed to get disprate-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = j2s_mp_42_02_0a_dsc_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	dsi->dsc = &ctx->dsc;
	dsi->dsc_slice_per_pkt = (slice_per_pkt == 2) ? 2 : 1;

	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 1;
	ctx->dsc.slice_height = 12;
	ctx->dsc.slice_width = 540;
	ctx->dsc.slice_count = 1080 / ctx->dsc.slice_width;
	ctx->dsc.pic_width = 1080;
	ctx->dsc.pic_height = 2340;
	ctx->dsc.bits_per_component = use_10bpc ? 10 : 8;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	device_create_file(dev, &dev_attr_repower);

	dev_info(dev, "thyme-panel-0a: probed (540x12 2-slice %ubpc spp=%u pps_%s)\n",
		 ctx->dsc.bits_per_component, dsi->dsc_slice_per_pkt,
		 pps_after_on ? "after" : "before");
	return 0;
}

static void j2s_mp_42_02_0a_dsc_remove(struct mipi_dsi_device *dsi)
{
	struct j2s_mp_42_02_0a_dsc *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	device_remove_file(&dsi->dev, &dev_attr_repower);

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id j2s_mp_42_02_0a_dsc_of_match[] = {
	{ .compatible = "mdss,j2s-mp-42-02-0a-dsc" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, j2s_mp_42_02_0a_dsc_of_match);

static struct mipi_dsi_driver j2s_mp_42_02_0a_dsc_driver = {
	.probe = j2s_mp_42_02_0a_dsc_probe,
	.remove = j2s_mp_42_02_0a_dsc_remove,
	.driver = {
		.name = "panel-j2s-mp-42-02-0a-dsc",
		.of_match_table = j2s_mp_42_02_0a_dsc_of_match,
	},
};
module_mipi_dsi_driver(j2s_mp_42_02_0a_dsc_driver);

MODULE_AUTHOR("Mi 10S thyme 0a panel port");
MODULE_DESCRIPTION("DRM driver for Xiaomi Mi 10S 42_02_0a cmd mode DSC DSI panel");
MODULE_LICENSE("GPL");
