#!/usr/bin/env python3
"""msm DPU: Night Light through the DSPP PCC block.

GNOME's Night Light needs a GAMMA_LUT on the CRTC; DPU on SDM845 exposes only
CTM, so Mutter reports "does not support color transforms". Advertise a 256
entry GAMMA_LUT and fold its per-channel end point (Night Light scales each
channel linearly) into the PCC matrix together with any CTM. Always reserve
the DSPPs for the CRTC, so the property works without a full modeset.

Usage: patch-msm-gamma-pcc.py DRM_MSM_DIR
"""
import pathlib
import sys

d = pathlib.Path(sys.argv[1]) / "disp" / "dpu1"


def swap(path, old, new):
    p = d / path
    s = p.read_text()
    if new in s:
        return
    assert s.count(old) == 1, f"{path}: {s.count(old)} matches for {old[:40]!r}"
    p.write_text(s.replace(old, new))


swap("dpu_crtc.c", """static void _dpu_crtc_get_pcc_coeff(struct drm_crtc_state *state,
		struct dpu_hw_pcc_cfg *cfg)
{
	struct drm_color_ctm *ctm;

	memset(cfg, 0, sizeof(struct dpu_hw_pcc_cfg));

	ctm = (struct drm_color_ctm *)state->ctm->data;

	if (!ctm)
		return;

	cfg->r.r = CONVERT_S3_15(ctm->matrix[0]);""",
"""#define GB2_GAMMA_LUT_SIZE	256

/* scale an unsigned S3.15 PCC coefficient by a 16-bit LUT end point */
static u32 gb2_pcc_scale(u32 coeff, u16 gain)
{
	return (u32)div_u64((u64)coeff * gain, 0xffff);
}

static void _dpu_crtc_get_pcc_coeff(struct drm_crtc_state *state,
		struct dpu_hw_pcc_cfg *cfg)
{
	struct drm_color_ctm *ctm;

	memset(cfg, 0, sizeof(struct dpu_hw_pcc_cfg));

	ctm = state->ctm ? (struct drm_color_ctm *)state->ctm->data : NULL;

	if (!ctm) {
		cfg->r.r = cfg->g.g = cfg->b.b = 1 << 15;
	} else {
		cfg->r.r = CONVERT_S3_15(ctm->matrix[0]);""")

swap("dpu_crtc.c", """	cfg->r.b = CONVERT_S3_15(ctm->matrix[6]);
	cfg->g.b = CONVERT_S3_15(ctm->matrix[7]);
	cfg->b.b = CONVERT_S3_15(ctm->matrix[8]);
}""", """	cfg->r.b = CONVERT_S3_15(ctm->matrix[6]);
	cfg->g.b = CONVERT_S3_15(ctm->matrix[7]);
	cfg->b.b = CONVERT_S3_15(ctm->matrix[8]);
	}

	if (state->gamma_lut) {
		const struct drm_color_lut *lut = state->gamma_lut->data;
		const struct drm_color_lut *top =
			&lut[drm_color_lut_size(state->gamma_lut) - 1];

		/* cfg->X.c is input X's weight in output channel c */
		cfg->r.r = gb2_pcc_scale(cfg->r.r, top->red);
		cfg->g.r = gb2_pcc_scale(cfg->g.r, top->red);
		cfg->b.r = gb2_pcc_scale(cfg->b.r, top->red);
		cfg->r.g = gb2_pcc_scale(cfg->r.g, top->green);
		cfg->g.g = gb2_pcc_scale(cfg->g.g, top->green);
		cfg->b.g = gb2_pcc_scale(cfg->b.g, top->green);
		cfg->r.b = gb2_pcc_scale(cfg->r.b, top->blue);
		cfg->g.b = gb2_pcc_scale(cfg->g.b, top->blue);
		cfg->b.b = gb2_pcc_scale(cfg->b.b, top->blue);
	}
}""")

swap("dpu_crtc.c", """		if (!state->ctm) {
			dspp->ops.setup_pcc(dspp, NULL);""",
"""		if (!state->ctm && !state->gamma_lut) {
			dspp->ops.setup_pcc(dspp, NULL);""")

swap("dpu_crtc.c", """		drm_crtc_enable_color_mgmt(crtc, 0, true, 0);""",
"""		drm_crtc_enable_color_mgmt(crtc, 0, true, GB2_GAMMA_LUT_SIZE);""")

swap("dpu_encoder.c", """	if (crtc_state->ctm)
		topology.num_dspp = topology.num_lm;""",
"""	/* always: CTM/GAMMA_LUT may be set later without a modeset */
	if (dpu_kms->catalog->dspp_count)
		topology.num_dspp = topology.num_lm;""")
print("msm: gamma LUT -> PCC")
