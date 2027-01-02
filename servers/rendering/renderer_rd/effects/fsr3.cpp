/**************************************************************************/
/*  fsr3.cpp                                                              */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "fsr3.h"

#include "core/math/math_funcs_binary.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererRD;

static_assert(sizeof(FSR3Context::Constants) % 16 == 0);

// As cbSPD and cbRCAS in ffx_fsr3upscaler_callbacks_glsl.h.
struct FSR3SPDConstants {
	uint32_t mips;
	uint32_t work_group_count;
	uint32_t work_group_offset[2];
	uint32_t render_size[2];
	uint32_t pad[2];
};

struct FSR3RCASConstants {
	float attenuation; // Read as bits by the shader.
	uint32_t pad[3];
};

static _FORCE_INLINE_ void push_texture(LocalVector<RD::Uniform> &r_uniforms, RID p_texture) {
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, r_uniforms.size(), p_texture));
}

static _FORCE_INLINE_ void push_image(LocalVector<RD::Uniform> &r_uniforms, RID p_image) {
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_IMAGE, r_uniforms.size(), p_image));
}

static _FORCE_INLINE_ void push_buffer(LocalVector<RD::Uniform> &r_uniforms, RID p_buffer) {
	r_uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, r_uniforms.size(), p_buffer));
}

FSR3Context::~FSR3Context() {
	// Last made first: the mip slices belong to their texture.
	for (uint32_t i = owned.size(); i > 0; i--) {
		if (owned[i - 1].is_valid()) {
			RD::get_singleton()->free_rid(owned[i - 1]);
		}
	}
}

FSR3Effect::FSR3Effect() {
	// Lanczos is computed (type 2 when upsampling, the reference when the history is read), so there's no table to bind.
	// The passes are kept at 32 bits and without wave operations: one path that runs on every card.
	String general_defines =
			"\n#define FFX_GPU\n"
			"\n#define FFX_GLSL 1\n"
			"\n#define FFX_SPD_NO_WAVE_OPERATIONS 1\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS 1\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS 0\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT 1\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH 1\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE 2\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE 0\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF 0\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF 0\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF 0\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_GODOT_REACTIVE_MASK_CLAMP 1\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_GODOT_SANITIZE_INPUT_COLOR 1\n"
			"\n#define FFX_FSR3UPSCALER_OPTION_GODOT_DERIVE_INVALID_MOTION_VECTORS 1\n";

	passes[PASS_PREPARE_INPUTS].shader = &shaders.prepare_inputs;
	passes[PASS_LUMA_PYRAMID].shader = &shaders.luma_pyramid;
	passes[PASS_SHADING_CHANGE_PYRAMID].shader = &shaders.shading_change_pyramid;
	passes[PASS_SHADING_CHANGE].shader = &shaders.shading_change;
	passes[PASS_PREPARE_REACTIVITY].shader = &shaders.prepare_reactivity;
	passes[PASS_LUMA_INSTABILITY].shader = &shaders.luma_instability;
	passes[PASS_ACCUMULATE].shader = &shaders.accumulate;
	passes[PASS_RCAS].shader = &shaders.rcas;

	for (Pass &pass : passes) {
		if (pass.shader == nullptr) {
			continue;
		}
		Vector<String> modes;
		modes.push_back("\n#define FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING 0\n");
		if (pass.shader == &shaders.accumulate) {
			modes.push_back("\n#define FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING 1\n");
		}
		pass.shader->initialize(modes, general_defines);
		pass.shader_version = pass.shader->version_create();
	}

	passes[PASS_ACCUMULATE_SHARPEN] = passes[PASS_ACCUMULATE];
	passes[PASS_ACCUMULATE_SHARPEN].variant = 1;

	RD::SamplerState state;
	state.mag_filter = RD::SAMPLER_FILTER_NEAREST;
	state.min_filter = RD::SAMPLER_FILTER_NEAREST;
	state.repeat_u = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
	state.repeat_v = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
	state.repeat_w = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
	state.min_lod = -1000.0f;
	state.max_lod = 1000.0f;
	state.anisotropy_max = 1.0;
	point_clamp_sampler = RD::get_singleton()->sampler_create(state);
	ERR_FAIL_COND(point_clamp_sampler.is_null());

	state.mag_filter = RD::SAMPLER_FILTER_LINEAR;
	state.min_filter = RD::SAMPLER_FILTER_LINEAR;
	linear_clamp_sampler = RD::get_singleton()->sampler_create(state);
	ERR_FAIL_COND(linear_clamp_sampler.is_null());
}

FSR3Effect::~FSR3Effect() {
	RD::get_singleton()->free_rid(point_clamp_sampler);
	RD::get_singleton()->free_rid(linear_clamp_sampler);

	for (int i = 0; i < PASS_MAX; i++) {
		if (i != PASS_ACCUMULATE_SHARPEN) { // Shares its version with PASS_ACCUMULATE.
			passes[i].shader->version_free(passes[i].shader_version);
		}
	}
}

bool FSR3Effect::_ensure_pipelines() {
	// All of them at once with the first context, so that none is made in the middle of play.
	for (Pass &pass : passes) {
		if (pass.pipeline.is_null()) {
			pass.shader_rid = pass.shader->version_get_shader(pass.shader_version, pass.variant);
			ERR_FAIL_COND_V(pass.shader_rid.is_null(), false);

			pass.pipeline = RD::get_singleton()->compute_pipeline_create(pass.shader_rid);
			ERR_FAIL_COND_V(pass.pipeline.is_null(), false);
		}
	}
	return true;
}

FSR3Context *FSR3Effect::create_context(Size2i p_internal_size, Size2i p_target_size) {
	ERR_FAIL_COND_V(!_ensure_pipelines(), nullptr);

	FSR3Context *context = memnew(FSR3Context);
	context->internal_size = p_internal_size;
	context->target_size = p_target_size;

	auto create_texture = [&](RD::DataFormat p_format, Size2i p_size, const char *p_name, uint32_t p_mipmaps = 1) -> RID {
		RD::TextureFormat tf;
		tf.format = p_format;
		tf.width = p_size.width;
		tf.height = p_size.height;
		tf.mipmaps = p_mipmaps;
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
		RID texture = RD::get_singleton()->texture_create(tf, RD::TextureView());
		RD::get_singleton()->set_resource_name(texture, String("FSR3 ") + p_name);
		context->owned.push_back(texture);
		return texture;
	};

	auto create_buffer = [&](uint32_t p_size) -> RID {
		RID buffer = RD::get_singleton()->uniform_buffer_create(p_size);
		context->owned.push_back(buffer);
		return buffer;
	};

	const Size2i half_size = (p_internal_size / 2).maxi(1);
	const Size2i one = Size2i(1, 1);

	for (uint32_t i = 0; i < 2; i++) {
		context->accumulation[i] = create_texture(RD::DATA_FORMAT_R8_UNORM, p_internal_size, "Accumulation");
		context->luma[i] = create_texture(RD::DATA_FORMAT_R16_SFLOAT, p_internal_size, "Luma");
		context->luma_history[i] = create_texture(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, p_internal_size, "Luma History");
		context->color_history[i] = create_texture(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, p_target_size, "Color History");
	}

	context->farthest_depth_or_luma_instability = create_texture(RD::DATA_FORMAT_R16_SFLOAT, p_internal_size, "Farthest Depth / Luma Instability");
	context->farthest_depth_mip1 = create_texture(RD::DATA_FORMAT_R16_SFLOAT, half_size, "Farthest Depth Mip 1");
	context->shading_change = create_texture(RD::DATA_FORMAT_R8_UNORM, half_size, "Shading Change");
	context->new_locks = create_texture(RD::DATA_FORMAT_R8_UNORM, p_target_size, "New Locks");
	context->dilated_reactive_masks = create_texture(RD::DATA_FORMAT_R8G8B8A8_UNORM, p_internal_size, "Dilated Reactive Masks");
	context->dilated_depth = create_texture(RD::DATA_FORMAT_R32_SFLOAT, p_internal_size, "Dilated Depth");
	context->dilated_motion_vectors = create_texture(RD::DATA_FORMAT_R16G16_SFLOAT, p_internal_size, "Dilated Motion Vectors");
	context->reconstructed_previous_depth = create_texture(RD::DATA_FORMAT_R32_UINT, p_internal_size, "Reconstructed Previous Depth");
	context->spd_atomic = create_texture(RD::DATA_FORMAT_R32_UINT, one, "SPD Atomic");
	context->frame_info = create_texture(RD::DATA_FORMAT_R32G32B32A32_SFLOAT, one, "Frame Info");
	context->exposure = create_texture(RD::DATA_FORMAT_R32_SFLOAT, one, "Exposure");
	context->no_mask = create_texture(RD::DATA_FORMAT_R8_UNORM, one, "No Mask");

	const uint32_t spd_mip_count = Math::get_num_bits(uint32_t(MAX(half_size.width, half_size.height)));
	context->spd_mips = create_texture(RD::DATA_FORMAT_R16G16_SFLOAT, half_size, "SPD Mips", spd_mip_count);
	for (uint32_t i = 0; i < FSR3Context::SPD_MIPS; i++) {
		// A very small viewport has fewer of them, but the shader wants something in every slot.
		context->spd_mip_slices[i] = RD::get_singleton()->texture_create_shared_from_slice(RD::TextureView(), context->spd_mips, 0, MIN(i, spd_mip_count - 1));
		context->owned.push_back(context->spd_mip_slices[i]);
	}

	context->constants_buffer = create_buffer(sizeof(FSR3Context::Constants));
	context->spd_buffer = create_buffer(sizeof(FSR3SPDConstants));
	context->rcas_buffer = create_buffer(sizeof(FSR3RCASConstants));

	RD::get_singleton()->texture_clear(context->no_mask, Color(0, 0, 0, 0), 0, 1, 0, 1);
	RD::get_singleton()->texture_clear(context->exposure, Color(context->exposure_value, 0, 0, 0), 0, 1, 0, 1);

	return context;
}

void FSR3Effect::_reset(FSR3Context *p_context) {
	RD *rd = RD::get_singleton();
	const Color zero = Color(0, 0, 0, 0);

	for (uint32_t i = 0; i < 2; i++) {
		rd->texture_clear(p_context->accumulation[i], zero, 0, 1, 0, 1);
		rd->texture_clear(p_context->luma[i], zero, 0, 1, 0, 1);
		rd->texture_clear(p_context->luma_history[i], zero, 0, 1, 0, 1);
		rd->texture_clear(p_context->color_history[i], zero, 0, 1, 0, 1);
	}
	rd->texture_clear(p_context->new_locks, zero, 0, 1, 0, 1);
	rd->texture_clear(p_context->spd_mips, zero, 0, rd->texture_get_format(p_context->spd_mips).mipmaps, 0, 1);
	rd->texture_clear(p_context->spd_atomic, zero, 0, 1, 0, 1);
	rd->texture_clear(p_context->frame_info, Color(-1, 1, 0, 0), 0, 1, 0, 1); // What AMD starts it with.
}

void FSR3Effect::_dispatch(PassID p_pass, const LocalVector<RD::Uniform> &p_uniforms, Size2i p_size, int p_group_size) {
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	ERR_FAIL_NULL(uniform_set_cache);

	const Pass &pass = passes[p_pass];
	RD::Uniform u_point_clamp_sampler(RD::UNIFORM_TYPE_SAMPLER, 0, point_clamp_sampler);
	RD::Uniform u_linear_clamp_sampler(RD::UNIFORM_TYPE_SAMPLER, 1, linear_clamp_sampler);

	RD::ComputeListID compute_list = RD::get_singleton()->compute_list_begin();
	RD::get_singleton()->compute_list_bind_compute_pipeline(compute_list, pass.pipeline);
	RD::get_singleton()->compute_list_bind_uniform_set(compute_list, uniform_set_cache->get_cache_vec(pass.shader_rid, 0, p_uniforms), 0);
	RD::get_singleton()->compute_list_bind_uniform_set(compute_list, uniform_set_cache->get_cache(pass.shader_rid, 1, u_point_clamp_sampler, u_linear_clamp_sampler), 1);
	RD::get_singleton()->compute_list_dispatch(compute_list, Math::division_round_up(p_size.width, p_group_size), Math::division_round_up(p_size.height, p_group_size), 1);
	RD::get_singleton()->compute_list_end();
}

void FSR3Effect::upscale(const Parameters &p_params) {
	ERR_FAIL_NULL(p_params.context);
	FSR3Context &ctx = *p_params.context;
	FSR3Context::Constants &constants = ctx.constants;
	RD *rd = RD::get_singleton();

	const Size2i render_size = ctx.internal_size;
	const Size2i target_size = ctx.target_size;
	const bool sharpen = p_params.sharpness > 1e-6f;
	const bool reset = ctx.reset || p_params.reset_accumulation;
	ctx.reset = false;

	constants.previous_jitter[0] = reset ? p_params.jitter.x : constants.jitter[0];
	constants.previous_jitter[1] = reset ? p_params.jitter.y : constants.jitter[1];
	constants.jitter[0] = p_params.jitter.x;
	constants.jitter[1] = p_params.jitter.y;

	// A context has one size for its whole life. AMD leaves the previous sizes at 0 on the first frame, which divides by 0.
	for (int i = 0; i < 2; i++) {
		constants.render_size[i] = constants.previous_render_size[i] = constants.max_render_size[i] = render_size[i];
		constants.upscale_size[i] = constants.previous_upscale_size[i] = constants.max_upscale_size[i] = target_size[i];
		constants.downscale_factor[i] = float(render_size[i]) / float(target_size[i]);
		constants.motion_vector_scale[i] = 1.0f; // Ours are in UV already, from this frame to the previous one.
		constants.motion_vector_jitter_cancellation[i] = 0.0f; // And have no jitter in them.
	}

	// The depth is reversed with a far plane that isn't infinite.
	const float q = p_params.z_near / (p_params.z_far - p_params.z_near);
	constants.device_to_view_depth[0] = -q;
	constants.device_to_view_depth[1] = q * p_params.z_far;
	constants.device_to_view_depth[2] = p_params.tan_half_fov.x;
	constants.device_to_view_depth[3] = p_params.tan_half_fov.y;
	constants.tan_half_fov = p_params.tan_half_fov.x;

	// How long the jitter takes to come round, which is as long as a pixel can wait to be seen again.
	const float ratio = float(target_size.width) / float(render_size.width);
	const int phase_count = int(8.0f * ratio * ratio);
	constants.jitter_phase_count = reset ? float(phase_count) : Math::move_toward(constants.jitter_phase_count, float(phase_count), 1.0f);

	constants.delta_time = CLAMP(p_params.delta_time, 0.0f, 1.0f);
	constants.delta_pre_exposure = 1.0f;
	constants.view_space_to_meters = 1.0f;
	constants.frame_index = reset ? 0.0f : constants.frame_index + 1.0f;

	constants.reactiveness_scale = 1.0f;
	constants.shading_change_scale = 1.0f;

	// AMD's tunables, set for grass and twigs in the wind: they uncover one another all the time, and each time the
	// history starts again. At AMD's defaults (1, 1/3 and -1/3) it stays so short there that they flicker more than with
	// FSR 2, still and on a walk.
	constants.velocity_factor = 0.0f; // History isn't cut short because something moves.
	constants.accumulation_added_per_frame = 1.0f; // It is trusted again a frame after it was lost.
	constants.min_disocclusion_accumulation = 1.0f / 3.0f; // And what was just uncovered keeps some.

	MaterialStorage::store_camera(p_params.reprojection, constants.reprojection);

	FSR3SPDConstants spd = {};
	const Size2i spd_groups = Size2i(Math::division_round_up(render_size.width, 64), Math::division_round_up(render_size.height, 64));
	spd.mips = MIN(Math::get_num_bits(uint32_t(MAX(render_size.width, render_size.height))) - 1, 12u);
	spd.work_group_count = spd_groups.width * spd_groups.height;
	spd.render_size[0] = render_size.width;
	spd.render_size[1] = render_size.height;

	rd->buffer_update(ctx.constants_buffer, 0, sizeof(constants), &constants);
	rd->buffer_update(ctx.spd_buffer, 0, sizeof(spd), &spd);

	if (sharpen) {
		FSR3RCASConstants rcas = {};
		rcas.attenuation = Math::pow(2.0f, 2.0f * p_params.sharpness - 2.0f);
		rd->buffer_update(ctx.rcas_buffer, 0, sizeof(rcas), &rcas);
	}

	if (p_params.exposure != ctx.exposure_value) {
		ctx.exposure_value = p_params.exposure;
		rd->texture_clear(ctx.exposure, Color(p_params.exposure, 0, 0, 0), 0, 1, 0, 1);
	}

	if (reset) {
		_reset(&ctx);
	}
	// The nearest depth is gathered with an atomic maximum: it starts at the far plane.
	rd->texture_clear(ctx.reconstructed_previous_depth, Color(0, 0, 0, 0), 0, 1, 0, 1);

	const uint32_t current = ctx.history_index;
	const uint32_t previous = current ^ 1;
	ctx.history_index = previous;

	const Size2i half_size = (render_size / 2).maxi(1);
	const RID reactive = p_params.reactive.is_valid() ? p_params.reactive : ctx.no_mask;

	// The bindings of each pass are numbered in order, as in AMD's ffx_fsr3upscaler_*_pass.glsl.
	thread_local LocalVector<RD::Uniform> uniforms;

	{
		// Motion and depth of the nearest pixel around, luma, and the depth seen from the previous frame.
		uniforms.clear();
		push_texture(uniforms, p_params.velocity);
		push_texture(uniforms, p_params.depth);
		push_texture(uniforms, p_params.color);
		push_image(uniforms, ctx.dilated_motion_vectors);
		push_image(uniforms, ctx.dilated_depth);
		push_image(uniforms, ctx.reconstructed_previous_depth);
		push_image(uniforms, ctx.farthest_depth_or_luma_instability);
		push_image(uniforms, ctx.luma[current]);
		push_buffer(uniforms, ctx.constants_buffer);
		_dispatch(PASS_PREPARE_INPUTS, uniforms, render_size, 8);
	}

	{
		uniforms.clear();
		push_texture(uniforms, ctx.luma[current]);
		push_texture(uniforms, ctx.farthest_depth_or_luma_instability);
		push_image(uniforms, ctx.spd_atomic);
		push_image(uniforms, ctx.frame_info);
		for (const RID &slice : ctx.spd_mip_slices) {
			push_image(uniforms, slice);
		}
		push_image(uniforms, ctx.farthest_depth_mip1);
		push_buffer(uniforms, ctx.constants_buffer);
		push_buffer(uniforms, ctx.spd_buffer);
		_dispatch(PASS_LUMA_PYRAMID, uniforms, render_size, 64);
	}

	{
		// How the light on a place has changed since the previous frame, at several sizes.
		uniforms.clear();
		push_texture(uniforms, ctx.luma[current]);
		push_texture(uniforms, ctx.luma[previous]);
		push_texture(uniforms, ctx.dilated_motion_vectors);
		push_texture(uniforms, ctx.exposure);
		push_image(uniforms, ctx.spd_atomic);
		for (const RID &slice : ctx.spd_mip_slices) {
			push_image(uniforms, slice);
		}
		push_buffer(uniforms, ctx.constants_buffer);
		push_buffer(uniforms, ctx.spd_buffer);
		_dispatch(PASS_SHADING_CHANGE_PYRAMID, uniforms, render_size, 64);
	}

	{
		uniforms.clear();
		push_texture(uniforms, ctx.spd_mips);
		push_image(uniforms, ctx.shading_change);
		push_buffer(uniforms, ctx.constants_buffer);
		_dispatch(PASS_SHADING_CHANGE, uniforms, half_size, 8);
	}

	{
		// What was hidden before, what moves apart, the masks; and the thin things to hold on to.
		uniforms.clear();
		push_texture(uniforms, ctx.reconstructed_previous_depth);
		push_texture(uniforms, ctx.dilated_motion_vectors);
		push_texture(uniforms, ctx.dilated_depth);
		push_texture(uniforms, reactive);
		push_texture(uniforms, ctx.no_mask); // TODO: Transparency & Composition mask is not implemented, as in FSR 2.
		push_texture(uniforms, ctx.accumulation[previous]);
		push_texture(uniforms, ctx.shading_change);
		push_texture(uniforms, ctx.luma[current]);
		push_texture(uniforms, ctx.exposure);
		push_image(uniforms, ctx.dilated_reactive_masks);
		push_image(uniforms, ctx.new_locks);
		push_image(uniforms, ctx.accumulation[current]);
		push_buffer(uniforms, ctx.constants_buffer);
		_dispatch(PASS_PREPARE_REACTIVITY, uniforms, render_size, 8);
	}

	{
		// What flickers from frame to frame though nothing has changed.
		uniforms.clear();
		push_texture(uniforms, ctx.exposure);
		push_texture(uniforms, ctx.dilated_reactive_masks);
		push_texture(uniforms, ctx.dilated_motion_vectors);
		push_texture(uniforms, ctx.frame_info);
		push_texture(uniforms, ctx.luma_history[previous]);
		push_texture(uniforms, ctx.farthest_depth_mip1);
		push_texture(uniforms, ctx.luma[current]);
		push_image(uniforms, ctx.luma_history[current]);
		push_image(uniforms, ctx.farthest_depth_or_luma_instability);
		push_buffer(uniforms, ctx.constants_buffer);
		_dispatch(PASS_LUMA_INSTABILITY, uniforms, render_size, 8);
	}

	{
		uniforms.clear();
		push_texture(uniforms, ctx.exposure);
		push_texture(uniforms, ctx.dilated_reactive_masks);
		push_texture(uniforms, ctx.dilated_motion_vectors);
		push_texture(uniforms, ctx.color_history[previous]);
		push_texture(uniforms, ctx.no_mask); // Where AMD has the Lanczos table, which the shader is built without.
		push_texture(uniforms, ctx.farthest_depth_mip1);
		push_texture(uniforms, ctx.luma[current]);
		push_texture(uniforms, ctx.farthest_depth_or_luma_instability);
		push_texture(uniforms, p_params.color);
		push_image(uniforms, ctx.color_history[current]);
		push_image(uniforms, p_params.output);
		push_image(uniforms, ctx.new_locks);
		push_buffer(uniforms, ctx.constants_buffer);
		_dispatch(sharpen ? PASS_ACCUMULATE_SHARPEN : PASS_ACCUMULATE, uniforms, target_size, 8);
	}

	if (sharpen) {
		uniforms.clear();
		push_texture(uniforms, ctx.exposure);
		push_texture(uniforms, ctx.color_history[current]);
		push_image(uniforms, p_params.output);
		push_buffer(uniforms, ctx.constants_buffer);
		push_buffer(uniforms, ctx.rcas_buffer);
		_dispatch(PASS_RCAS, uniforms, target_size, 16);
	}
}
