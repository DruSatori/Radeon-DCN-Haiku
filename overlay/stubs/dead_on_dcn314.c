/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Entry points DC references but never reaches on DCN 3.1.4 (plan P1c 2,
 * DC-SHIM-MEASUREMENT.md section 1): the SPL scaler (use_spl = false), DML2
 * (using_dml2 = false) and the v1 VBIOS parser (Phoenix has atomfirmware,
 * bios_parser2). Linking them in would add 46+ files. Each stub fails the
 * way its caller tolerates and reports itself through hdcn_warn, so "dead"
 * is proven by a zero warn count, not assumed. Prototypes are restated here
 * with forward-declared pointer types (ABI-identical to DC's declarations).
 */
#include <hdcn_linux.h>

struct spl_in;
struct spl_out;
struct pipe_ctx;
struct dc;
struct dml2_configuration_options;
struct dml2_context;
struct bp_init_data;
struct dc_bios;

#define DEAD() hdcn_warn(__FILE__, __LINE__, __func__)

bool spl_calculate_scaler_params(struct spl_in *in, struct spl_out *out);
void translate_SPL_in_params_from_pipe_ctx(struct pipe_ctx *p, struct spl_in *in);
void translate_SPL_out_params_to_pipe_ctx(struct pipe_ctx *p, struct spl_out *out);
bool dml2_create(const struct dc *dc, const struct dml2_configuration_options *c,
	struct dml2_context **dml2);
bool dml2_create_copy(struct dml2_context **dst, struct dml2_context *src);
void dml2_destroy(struct dml2_context *dml2);
struct dc_bios *bios_parser_create(struct bp_init_data *init, int dce_version);

bool spl_calculate_scaler_params(struct spl_in *in, struct spl_out *out)
{
	DEAD();
	return false;
}

void translate_SPL_in_params_from_pipe_ctx(struct pipe_ctx *p, struct spl_in *in)
{
	DEAD();
}

void translate_SPL_out_params_to_pipe_ctx(struct pipe_ctx *p, struct spl_out *out)
{
	DEAD();
}

bool dml2_create(const struct dc *dc, const struct dml2_configuration_options *c,
	struct dml2_context **dml2)
{
	DEAD();
	*dml2 = NULL;
	return false;
}

bool dml2_create_copy(struct dml2_context **dst, struct dml2_context *src)
{
	DEAD();
	*dst = NULL;
	return false;
}

void dml2_destroy(struct dml2_context *dml2)
{
	if (dml2 != NULL)
		DEAD();
}

struct dc_bios *bios_parser_create(struct bp_init_data *init, int dce_version)
{
	DEAD();
	return NULL;
}
