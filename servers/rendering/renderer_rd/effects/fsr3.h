/**************************************************************************/
/*  fsr3.h                                                                */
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

#pragma once

#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_accumulate_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_luma_instability_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_luma_pyramid_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_prepare_inputs_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_prepare_reactivity_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_rcas_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_shading_change_pass.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/fsr3/fsr3_shading_change_pyramid_pass.glsl.gen.h"

// AMD FSR 3.1's upscaler (no frame generation). Only AMD's shaders are used: what their C++ does around them
// (textures, constants, the order of the passes) is done here with RenderingDevice, because its types have the same
// names as the ones FSR 2 brings along.

namespace RendererRD {

class FSR3Context {
public:
	// As cbFSR3Upscaler in ffx_fsr3upscaler_callbacks_glsl.h.
	struct Constants {
		int32_t render_size[2];
		int32_t previous_render_size[2];
		int32_t upscale_size[2];
		int32_t previous_upscale_size[2];
		int32_t max_render_size[2];
		int32_t max_upscale_size[2];
		float device_to_view_depth[4];
		float jitter[2];
		float previous_jitter[2];
		float motion_vector_scale[2];
		float downscale_factor[2];
		float motion_vector_jitter_cancellation[2];
		float tan_half_fov;
		float jitter_phase_count;
		float delta_time;
		float delta_pre_exposure;
		float view_space_to_meters;
		float frame_index;
		float velocity_factor;
		float reactiveness_scale;
		float shading_change_scale;
		float accumulation_added_per_frame;
		float min_disocclusion_accumulation;
		float pad[3];
		float reprojection[16];
	};

	static constexpr uint32_t SPD_MIPS = 6;

	Size2i internal_size;
	Size2i target_size;
	Constants constants = {};
	float exposure_value = 1.0f;
	bool reset = true; // Nothing in the history yet.
	uint32_t history_index = 0; // Which one of each pair below is written this frame.

	// One frame's result is the next one's history.
	RID accumulation[2];
	RID luma[2];
	RID luma_history[2];
	RID color_history[2];

	// Made and used within a frame.
	RID farthest_depth_or_luma_instability; // The first one is no longer needed once the second is written.
	RID farthest_depth_mip1;
	RID shading_change;
	RID new_locks;
	RID spd_mips;
	RID spd_mip_slices[SPD_MIPS];
	RID spd_atomic;
	RID dilated_reactive_masks;
	RID dilated_depth;
	RID dilated_motion_vectors;
	RID reconstructed_previous_depth;
	RID frame_info;
	RID exposure;
	RID no_mask;

	RID constants_buffer;
	RID spd_buffer;
	RID rcas_buffer;

	LocalVector<RID> owned;

	~FSR3Context();
};

class FSR3Effect {
public:
	struct Parameters {
		FSR3Context *context = nullptr;
		RID color;
		RID depth;
		RID velocity;
		RID reactive;
		RID output;
		float z_near = 0.0f;
		float z_far = 0.0f;
		Vector2 tan_half_fov;
		Vector2 jitter; // In pixels of the internal size.
		float delta_time = 0.0f; // In seconds.
		float exposure = 1.0f; // What the tonemapper will multiply the colour by.
		float sharpness = 0.0f;
		bool reset_accumulation = false;
		Projection reprojection;
	};

	FSR3Effect();
	~FSR3Effect();
	FSR3Context *create_context(Size2i p_internal_size, Size2i p_target_size);
	void upscale(const Parameters &p_params);

private:
	enum PassID {
		PASS_PREPARE_INPUTS,
		PASS_LUMA_PYRAMID,
		PASS_SHADING_CHANGE_PYRAMID,
		PASS_SHADING_CHANGE,
		PASS_PREPARE_REACTIVITY,
		PASS_LUMA_INSTABILITY,
		PASS_ACCUMULATE,
		PASS_ACCUMULATE_SHARPEN,
		PASS_RCAS,
		PASS_MAX,
	};

	struct Pass {
		ShaderRD *shader = nullptr;
		RID shader_version;
		uint32_t variant = 0;
		RID shader_rid;
		RID pipeline;
	};

	struct {
		Fsr3PrepareInputsPassShaderRD prepare_inputs;
		Fsr3LumaPyramidPassShaderRD luma_pyramid;
		Fsr3ShadingChangePyramidPassShaderRD shading_change_pyramid;
		Fsr3ShadingChangePassShaderRD shading_change;
		Fsr3PrepareReactivityPassShaderRD prepare_reactivity;
		Fsr3LumaInstabilityPassShaderRD luma_instability;
		Fsr3AccumulatePassShaderRD accumulate;
		Fsr3RcasPassShaderRD rcas;
	} shaders;

	Pass passes[PASS_MAX];
	RID point_clamp_sampler;
	RID linear_clamp_sampler;

	bool _ensure_pipelines();
	void _reset(FSR3Context *p_context);
	void _dispatch(PassID p_pass, const LocalVector<RD::Uniform> &p_uniforms, Size2i p_size, int p_group_size);
};

} // namespace RendererRD
