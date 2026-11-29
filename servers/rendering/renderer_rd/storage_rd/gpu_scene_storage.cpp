/**************************************************************************/
/*  gpu_scene_storage.cpp                                                 */
/**************************************************************************/
#include "gpu_scene_storage.h"

#include "core/object/callable_mp.h"
#include "material_storage.h"
#include "mesh_storage.h"
#include "texture_storage.h"

using namespace RendererRD;

struct HeavyCmp {
	_FORCE_INLINE_ bool operator()(const Vector4i &a, const Vector4i &b) const { return a.w > b.w; }
};

GPUSceneStorage *GPUSceneStorage::singleton = nullptr;

static LocalVector<RID> gpu_scenes; // every scene, in creation order (select walks them)

GPUSceneStorage::GPUSceneStorage() {
	singleton = this;
}

GPUSceneStorage::~GPUSceneStorage() {
	while (gpu_scenes.size()) {
		scene_free(gpu_scenes[gpu_scenes.size() - 1]);
	}
	if (shader_version.is_valid()) {
		shader.version_free(shader_version);
	}
	singleton = nullptr;
}

void GPUSceneStorage::_ensure_shader() {
	if (shader_version.is_valid()) {
		return;
	}
	Vector<String> modes;
	modes.push_back("\n#define MODE_COUNT\n");
	modes.push_back("\n#define MODE_SCAN\n");
	modes.push_back("\n#define MODE_TOP\n");
	modes.push_back("\n#define MODE_EMIT\n");
	modes.push_back("\n#define MODE_WRITE\n");
	modes.push_back("\n#define MODE_GEN_EMIT\n");
	modes.push_back("\n#define MODE_BOUNDS\n");
	modes.push_back("\n#define MODE_CHUNKS\n");
	shader.initialize(modes);
	shader_version = shader.version_create();
	for (int i = 0; i < MODE_MAX; i++) {
		shaders[i] = shader.version_get_shader(shader_version, i);
		pipelines[i] = RD::get_singleton()->compute_pipeline_create(shaders[i]);
	}
}

void GPUSceneStorage::_free_buffer(RID &p_buffer) {
	if (p_buffer.is_valid()) {
		RD::get_singleton()->free_rid(p_buffer);
		p_buffer = RID();
	}
}

RID GPUSceneStorage::_storage(const Vector<uint8_t> &p_data, uint32_t p_min_size, bool p_indirect) {
	uint32_t size = MAX((uint32_t)p_data.size(), p_min_size);
	size = (size + 15u) & ~15u;
	Vector<uint8_t> data = p_data;
	if ((uint32_t)data.size() < size) {
		int old = data.size();
		data.resize(size);
		memset(data.ptrw() + old, 0, size - old);
	}
	return RD::get_singleton()->storage_buffer_create(size, data, p_indirect ? RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT : 0);
}

RID GPUSceneStorage::scene_allocate() {
	return scene_owner.allocate_rid();
}

void GPUSceneStorage::scene_initialize(RID p_rid) {
	scene_owner.initialize_rid(p_rid, Scene());
	gpu_scenes.push_back(p_rid);
}

void GPUSceneStorage::scene_free(RID p_rid) {
	Scene *s = scene_owner.get_or_null(p_rid);
	ERR_FAIL_NULL(s);
	MeshStorage *ms = MeshStorage::get_singleton();
	for (const Batch &b : s->batches) {
		if (ms && ms->owns_multimesh(b.multimesh)) {
			ms->_multimesh_set_gpu_scene(b.multimesh, RID(), 0, -1, RID());
		}
	}
	RID *bufs[] = { &s->b_instances, &s->b_archetypes, &s->b_levels, &s->b_draws, &s->b_pieces, &s->b_groups, &s->b_batches,
		&s->b_views, &s->b_counts, &s->b_segments, &s->b_commands, &s->b_draw_counts, &s->b_output, &s->b_stats, &s->b_occ,
		&s->b_hzb, &s->b_stamps, &s->b_picks, &s->b_gen_counts,
		&s->b_chunks, &s->b_chunk_vis, &s->b_dirty };
	for (Generator &g : s->generators) {
		if (g.shader.is_valid()) {
			RD::get_singleton()->free_rid(g.shader);
		}
		_free_buffer(g.b_params);
	}
	for (RID *b : bufs) {
		_free_buffer(*b); // (the uniform sets go with them)
	}
	gpu_scenes.erase(p_rid);
	scene_owner.free(p_rid);
}

void GPUSceneStorage::scene_set_scenario(RID p_scene, RID p_scenario) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	s->scenario = p_scenario;
}

int GPUSceneStorage::scene_add_batch(RID p_scene, RID p_multimesh, const Vector<int32_t> &p_pieces, int p_shadow_mode, int p_surface) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL_V(s, -1);
	MeshStorage *ms = MeshStorage::get_singleton();
	ERR_FAIL_COND_V_MSG(!ms->owns_multimesh(p_multimesh), -1, "GPU scene batch: not a MultiMesh.");
	ERR_FAIL_COND_V_MSG(p_pieces.size() % 3 != 0 || p_pieces.is_empty(), -1, "GPU scene batch: pieces are (index count, first index, vertex offset) triples.");
	Batch b;
	b.multimesh = p_multimesh;
	b.surface = (uint32_t)MAX(p_surface, 0);
	b.first_piece = s->piece_total;
	b.piece_count = p_pieces.size() / 3;
	b.shadow_mode = p_shadow_mode;
	const uint32_t index = s->batches.size();
	for (uint32_t i = 0; i < b.piece_count; i++) {
		s->pieces.push_back((uint32_t)p_pieces[i * 3 + 0]);
		s->pieces.push_back((uint32_t)p_pieces[i * 3 + 1]);
		s->pieces.push_back((uint32_t)p_pieces[i * 3 + 2]);
		s->pieces.push_back(index);
	}
	s->piece_total += b.piece_count;
	s->batches.push_back(b);
	s->tables_dirty = true;
	return (int)index;
}

void GPUSceneStorage::_rebuild_tables(Scene *s) {
	// the pieces, the batches and every buffer sized by them
	Vector<uint8_t> pd;
	pd.resize(s->pieces.size() * 4);
	if (s->pieces.size()) {
		memcpy(pd.ptrw(), s->pieces.ptr(), pd.size());
	}
	_free_buffer(s->b_pieces);
	s->b_pieces = _storage(pd);

	_free_buffer(s->b_batches);
	s->b_batches = _storage(Vector<uint8_t>(), MAX(1u, s->batches.size()) * 16);

	const uint32_t entries = MAX_VIEWS * MAX(1u, s->piece_total);
	const uint32_t segs = MAX_VIEWS * MAX(1u, s->batches.size());
	_free_buffer(s->b_counts);
	s->b_counts = _storage(Vector<uint8_t>(), entries * 4);
	_free_buffer(s->b_commands);
	s->b_commands = _storage(Vector<uint8_t>(), entries * COMMAND_BYTES, true);
	_free_buffer(s->b_segments);
	s->b_segments = _storage(Vector<uint8_t>(), segs * 16);
	_free_buffer(s->b_draw_counts);
	s->b_draw_counts = _storage(Vector<uint8_t>(), segs * 4, true);
	if (s->b_views.is_null()) {
		s->b_views = _storage(Vector<uint8_t>(), MAX_VIEWS * sizeof(GPUView));
	}
	if (s->b_stats.is_null()) {
		s->b_stats = _storage(Vector<uint8_t>(), (2 + MAX_VIEWS) * 4);
	}
	if (s->b_output.is_null()) {
		s->b_output = _storage(Vector<uint8_t>(), s->output_capacity * OUTPUT_BYTES);
	}
	// (select() points the batches' MultiMeshes at the shared output)
	s->tables_dirty = false;
	s->sets_dirty = true;
}

void GPUSceneStorage::scene_set_archetypes(RID p_scene, const Vector<float> &p_spheres, const Vector<int32_t> &p_archetype_levels, const Vector<float> &p_level_data, const Vector<int32_t> &p_level_draws, const Vector<int32_t> &p_draws) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	const int na = p_spheres.size() / 4;
	const int nl = p_level_data.size() / 13;
	const int nd = p_draws.size() / 2;
	ERR_FAIL_COND_MSG(p_archetype_levels.size() != na * 2, "GPU scene archetypes: 4 floats (sphere) and 2 ints (first level, level count) each.");
	ERR_FAIL_COND_MSG(p_level_draws.size() != nl * 2, "GPU scene levels: 13 floats (error, local rows) and 2 ints (first draw, draw count) each.");

	Vector<uint8_t> ad;
	ad.resize(na * 32);
	for (int i = 0; i < na; i++) {
		float *f = (float *)(ad.ptrw() + i * 32);
		uint32_t *u = (uint32_t *)f;
		f[0] = p_spheres[i * 4 + 0];
		f[1] = p_spheres[i * 4 + 1];
		f[2] = p_spheres[i * 4 + 2];
		f[3] = p_spheres[i * 4 + 3];
		u[4] = (uint32_t)p_archetype_levels[i * 2 + 0];
		u[5] = (uint32_t)MAX(1, p_archetype_levels[i * 2 + 1]);
		u[6] = 0;
		u[7] = 0;
		ERR_FAIL_COND_MSG(p_archetype_levels[i * 2] + p_archetype_levels[i * 2 + 1] > nl, "GPU scene archetype: levels out of range.");
	}
	Vector<uint8_t> ld;
	ld.resize(nl * 64);
	for (int i = 0; i < nl; i++) {
		float *f = (float *)(ld.ptrw() + i * 64);
		uint32_t *u = (uint32_t *)f;
		const float *src = p_level_data.ptr() + i * 13;
		f[0] = src[0];
		u[1] = (uint32_t)p_level_draws[i * 2 + 0];
		u[2] = (uint32_t)p_level_draws[i * 2 + 1];
		bool local = false;
		for (int k = 1; k < 13; k++) {
			local = local || src[k] != 0.0f;
		}
		u[3] = local ? 1 : 0;
		for (int k = 0; k < 12; k++) {
			f[4 + k] = src[1 + k];
		}
		ERR_FAIL_COND_MSG(p_level_draws[i * 2] + p_level_draws[i * 2 + 1] > nd, "GPU scene level: draws out of range.");
	}
	Vector<uint8_t> dd;
	dd.resize(nd * 4);
	for (int i = 0; i < nd; i++) {
		const int b = p_draws[i * 2], p = p_draws[i * 2 + 1];
		ERR_FAIL_INDEX_MSG(b, (int)s->batches.size(), "GPU scene draw: no such batch (add the batches first).");
		ERR_FAIL_INDEX_MSG(p, (int)s->batches[b].piece_count, "GPU scene draw: no such piece in its batch.");
		((uint32_t *)dd.ptrw())[i] = s->batches[b].first_piece + (uint32_t)p;
	}
	_free_buffer(s->b_archetypes);
	_free_buffer(s->b_levels);
	_free_buffer(s->b_draws);
	s->b_archetypes = _storage(ad);
	s->b_levels = _storage(ld);
	s->b_draws = _storage(dd);
	s->sets_dirty = true;
	s->dirty_chunks.clear();
	for (uint32_t c = 0; c < s->dirty_mark.size(); c++) {
		s->dirty_mark[c] = 1;
		s->dirty_chunks.push_back(c);
	}
}

void GPUSceneStorage::scene_set_instances(RID p_scene, int p_first, const Vector<float> &p_data, const Vector<int32_t> &p_meta) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	ERR_FAIL_COND(p_first < 0);
	const int n = p_data.size() / 16;
	ERR_FAIL_COND_MSG(p_data.size() != n * 16 || p_meta.size() != n * 4, "GPU scene instances: 16 floats (transform rows, custom) and 4 ints (archetype, group, flags, 0) each.");
	if (n == 0) {
		return;
	}
	const uint32_t need = (uint32_t)p_first + (uint32_t)n;
	RD *rd = RD::get_singleton();
	if (need > s->instance_capacity) {
		_realloc_instances(s, MAX(need, MAX(1024u, s->instance_capacity * 2))); // (doubled)
	}
	Vector<uint8_t> d;
	d.resize(n * INSTANCE_BYTES);
	for (int i = 0; i < n; i++) {
		float *f = (float *)(d.ptrw() + i * INSTANCE_BYTES);
		uint32_t *u = (uint32_t *)f;
		memcpy(f, p_data.ptr() + i * 16, 16 * sizeof(float));
		u[16] = (uint32_t)p_meta[i * 4 + 0];
		u[17] = p_meta[i * 4 + 1] < 0 ? 0xFFFFFFFFu : (uint32_t)p_meta[i * 4 + 1];
		u[18] = (uint32_t)p_meta[i * 4 + 2];
		u[19] = 0;
	}
	rd->buffer_update(s->b_instances, (uint32_t)p_first * INSTANCE_BYTES, d.size(), d.ptr());
	s->instance_count = MAX(s->instance_count, need);
	// (their chunks re-bounded before the next selection)
	for (uint32_t c = (uint32_t)p_first / CHUNK; c <= (need - 1) / CHUNK; c++) {
		while (c >= s->dirty_mark.size()) {
			s->dirty_mark.push_back(0);
		}
		if (!s->dirty_mark[c]) {
			s->dirty_mark[c] = 1;
			s->dirty_chunks.push_back(c);
		}
	}
}

// The instance buffer with room for p_capacity set instances (the old ones copied over on the GPU) and the sources'
// regions past them.
void GPUSceneStorage::_realloc_instances(Scene *s, uint32_t p_capacity) {
	RD *rd = RD::get_singleton();
	s->src_total = 0;
	for (Generator &g : s->generators) {
		if (g.is_source) {
			g.base = p_capacity + s->src_total;
			s->src_total += g.capacity;
			g.set0 = RID(); // (made again on the new buffer)
		}
	}
	RID nb = _storage(Vector<uint8_t>(), MAX(1u, p_capacity + s->src_total) * INSTANCE_BYTES);
	if (s->b_instances.is_valid()) {
		const uint32_t keep = MIN(p_capacity, s->instance_capacity);
		if (keep) {
			rd->buffer_copy(s->b_instances, nb, 0, 0, keep * INSTANCE_BYTES);
		}
		rd->free_rid(s->b_instances);
	}
	s->b_instances = nb;
	s->instance_capacity = p_capacity;
	s->sets_dirty = true;
}

void GPUSceneStorage::scene_set_instance_count(RID p_scene, int p_count) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	s->instance_count = CLAMP((uint32_t)MAX(p_count, 0), 0u, s->instance_capacity);
}

void GPUSceneStorage::scene_set_groups(RID p_scene, const Vector<float> &p_data, const Vector<int32_t> &p_parents) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	const int n = p_parents.size();
	ERR_FAIL_COND_MSG(p_data.size() != n * 5, "GPU scene groups: 5 floats (world sphere, error) and a parent (-1: none) each.");
	Vector<uint8_t> gd;
	gd.resize(n * 32);
	for (int i = 0; i < n; i++) {
		float *f = (float *)(gd.ptrw() + i * 32);
		uint32_t *u = (uint32_t *)f;
		for (int k = 0; k < 5; k++) {
			f[k] = p_data[i * 5 + k];
		}
		u[5] = p_parents[i] < 0 ? 0xFFFFFFFFu : (uint32_t)p_parents[i];
		u[6] = 0;
		u[7] = 0;
	}
	_free_buffer(s->b_groups);
	s->b_groups = _storage(gd);
	s->group_count = n;
	s->sets_dirty = true;
}

void GPUSceneStorage::scene_set_capacity(RID p_scene, int p_instances) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	const uint32_t cap = MAX(1024u, (uint32_t)MAX(p_instances, 0));
	if (cap == s->output_capacity && s->b_output.is_valid()) {
		return;
	}
	s->output_capacity = cap;
	_realloc_output(s, p_scene);
}

void GPUSceneStorage::_realloc_output(Scene *s, RID p_scene) {
	// the selection's slots, then each generator's region
	s->gen_total = 0;
	for (Generator &g : s->generators) {
		if (g.is_source) {
			continue;
		}
		g.base = s->output_capacity + s->gen_total;
		s->gen_total += g.capacity;
		g.dirty = true;
	}
	_free_buffer(s->b_output);
	s->b_output = _storage(Vector<uint8_t>(), (s->output_capacity + s->gen_total) * OUTPUT_BYTES);
	MeshStorage *ms = MeshStorage::get_singleton();
	for (uint32_t i = 0; i < s->batches.size(); i++) {
		if (ms->owns_multimesh(s->batches[i].multimesh)) {
			ms->_multimesh_set_gpu_scene(s->batches[i].multimesh, p_scene, s->batches[i].surface, i, s->b_output);
		}
	}
	s->sets_dirty = true;
}

String GPUSceneStorage::gen_header(int p_textures, bool p_source) {
	// (what every generator's source can use: the views, the output, its counter and params, its textures, gen_emit)
	String h = R"(#version 450
#define MAX_VIEWS 16
struct View {
	vec4 planes[6];
	vec4 eye;   // xyz eye, w: 1 orthographic
	vec4 lod;   // x pixels a metre at unit distance, y the error threshold (pixels), z planes used
	vec4 pad;
};
layout(set = 0, binding = 0, std430) restrict readonly buffer Views { View data[]; } views;
layout(set = 0, binding = 1, std430) restrict writeonly buffer Output { vec4 data[]; } outputs;
layout(set = 0, binding = 2, std430) restrict buffer Counters { uint data[]; } counters;
layout(set = 0, binding = 3, std430) restrict readonly buffer Params { vec4 data[]; } params;
layout(push_constant, std430) uniform Gen {
	uint view;      // the view generated for (0: the camera)
	uint base;      // the first output slot
	uint capacity;  // slots
	uint counter;   // its counter
	uint frame;
	uint pad0;
	uint pad1;
	uint pad2;
} gen;
// one instance out: the transform's rows (a MultiMesh's layout) and custom data; false: the region is full
bool gen_emit(vec4 r0, vec4 r1, vec4 r2, vec4 custom) {
	uint slot = atomicAdd(counters.data[gen.counter], 1u);
	if (slot >= gen.capacity) {
		return false;
	}
	uint o = (gen.base + slot) * 4u;
	outputs.data[o + 0u] = r0;
	outputs.data[o + 1u] = r1;
	outputs.data[o + 2u] = r2;
	outputs.data[o + 3u] = custom;
	return true;
}
// whether a sphere is in the view's frustum
bool gen_in_view(View v, vec3 c, float r) {
	uint n = uint(v.lod.z);
	for (uint i = 0u; i < n; i++) {
		if (dot(v.planes[i].xyz, c) - v.planes[i].w > r) {
			return false;
		}
	}
	return true;
}
)";
	if (p_source) {
		// (a source's binding 1 is the instances: gen_instance in place of gen_emit)
		int a = h.find("layout(set = 0, binding = 1"), b = h.find("\n", a);
		h = h.substr(0, a) + "struct GenInstance { vec4 xf[3]; vec4 custom; uint archetype; uint group; uint flags; uint id; };\nlayout(set = 0, binding = 1, std430) restrict writeonly buffer Instances { GenInstance data[]; } instances_out;" + h.substr(b);
		a = h.find("// one instance out:");
		b = h.find("// whether a sphere is in the view");
		h = h.substr(0, a) + R"(// one instance out: the transform's rows (a MultiMesh's layout), custom data, its archetype and an id that stays its
// own from frame to frame (its occlusion stamp goes by it); false: the region is full
bool gen_instance(vec4 r0, vec4 r1, vec4 r2, vec4 custom, uint archetype, uint id) {
	uint slot = atomicAdd(counters.data[gen.counter], 1u);
	if (slot >= gen.capacity) {
		return false;
	}
	uint o = gen.base + slot;
	instances_out.data[o].xf[0] = r0;
	instances_out.data[o].xf[1] = r1;
	instances_out.data[o].xf[2] = r2;
	instances_out.data[o].custom = custom;
	instances_out.data[o].archetype = archetype;
	instances_out.data[o].group = 0xFFFFFFFFu;
	instances_out.data[o].flags = 0u;
	instances_out.data[o].id = id;
	return true;
}
)" + h.substr(b);
	}
	for (int i = 0; i < p_textures; i++) {
		h += vformat("layout(set = 1, binding = %d) uniform sampler2D gen_tex%d;\n", i, i);
	}
	h += "#line 1\n";
	return h;
}

bool GPUSceneStorage::_gen_prepare(Scene *s, Generator &g) {
	RD *rd = RD::get_singleton();
	if (!g.has_inputs) {
		return false;
	}
	if (g.dirty) {
		g.dirty = false;
		if (g.pipeline.is_valid()) {
			rd->free_rid(g.shader); // (its pipeline and sets go with it)
			g.pipeline = RID();
			g.shader = RID();
			g.set0 = RID();
			g.set1 = RID();
		}
		g.error = "";
		const String src = gen_header(g.textures.size(), g.source_kind()) + g.source;
		String err;
		Vector<uint8_t> spirv = rd->shader_compile_spirv_from_source(RD::SHADER_STAGE_COMPUTE, src, RD::SHADER_LANGUAGE_GLSL, &err, false);
		if (spirv.is_empty()) {
			g.error = err;
			ERR_PRINT("GPU scene generator: the source didn't compile:\n" + err);
			return false;
		}
		Vector<RD::ShaderStageSPIRVData> stages;
		RD::ShaderStageSPIRVData sd;
		sd.shader_stage = RD::SHADER_STAGE_COMPUTE;
		sd.spirv = spirv;
		stages.push_back(sd);
		g.shader = rd->shader_create_from_spirv(stages, "GPU scene generator");
		if (g.shader.is_null()) {
			g.error = "shader_create_from_spirv failed";
			return false;
		}
		g.pipeline = rd->compute_pipeline_create(g.shader);
		Vector<uint8_t> pd;
		pd.resize(MAX(16, ((g.params.size() * 4 + 15) / 16) * 16));
		memset(pd.ptrw(), 0, pd.size());
		if (g.params.size()) {
			memcpy(pd.ptrw(), g.params.ptr(), g.params.size() * 4);
		}
		_free_buffer(g.b_params);
		g.b_params = _storage(pd);
		g.params_bytes = pd.size();
	}
	if (g.pipeline.is_null()) {
		return false;
	}
	if (g.set0.is_null() || !rd->uniform_set_is_valid(g.set0)) {
		RID bufs[4] = { s->b_views, g.source_kind() ? s->b_instances : s->b_output, s->b_gen_counts, g.b_params };
		Vector<RD::Uniform> u0;
		for (int i = 0; i < 4; i++) {
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = i;
			u.append_id(bufs[i]);
			u0.push_back(u);
		}
		g.set0 = rd->uniform_set_create(u0, g.shader, 0);
	}
	if (g.textures.size() && (g.set1.is_null() || !rd->uniform_set_is_valid(g.set1))) {
		TextureStorage *ts = TextureStorage::get_singleton();
		RID samp = MaterialStorage::get_singleton()->samplers_rd_get_default().get_sampler(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
		Vector<RD::Uniform> u1;
		for (uint32_t i = 0; i < g.textures.size(); i++) {
			RID t = ts->texture_get_rd_texture(g.textures[i]);
			if (t.is_null()) {
				return false; // (not uploaded yet)
			}
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
			u.binding = i;
			u.append_id(samp);
			u.append_id(t);
			u1.push_back(u);
		}
		g.set1 = rd->uniform_set_create(u1, g.shader, 1);
	}
	return g.set0.is_valid();
}

int GPUSceneStorage::scene_add_generator(RID p_scene, int p_batch, int p_piece, const String &p_source, int p_capacity) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL_V(s, -1);
	Generator g;
	g.is_source = p_batch < 0; // (a source: no batch)
	if (!g.is_source) {
		ERR_FAIL_INDEX_V(p_batch, (int)s->batches.size(), -1);
		ERR_FAIL_INDEX_V(p_piece, (int)s->batches[p_batch].piece_count, -1);
		g.batch = p_batch;
		g.piece = p_piece;
	}
	g.capacity = (uint32_t)((MAX(p_capacity, 64) + 63) & ~63);
	g.source = p_source;
	s->generators.push_back(g);
	_free_buffer(s->b_gen_counts);
	s->b_gen_counts = _storage(Vector<uint8_t>(), MAX(1u, s->generators.size()) * 4, true);
	if (g.is_source) {
		_realloc_instances(s, s->instance_capacity);
	} else {
		_realloc_output(s, p_scene);
	}
	return (int)s->generators.size() - 1;
}

void GPUSceneStorage::scene_set_generator_source(RID p_scene, int p_generator, const String &p_source) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	ERR_FAIL_INDEX(p_generator, (int)s->generators.size());
	s->generators[p_generator].source = p_source;
	s->generators[p_generator].dirty = true;
}

void GPUSceneStorage::scene_set_generator_inputs(RID p_scene, int p_generator, const TypedArray<RID> &p_textures, const Vector<float> &p_params, const Vector2i &p_groups) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	ERR_FAIL_INDEX(p_generator, (int)s->generators.size());
	Generator &g = s->generators[p_generator];
	const bool tex_changed = (int)g.textures.size() != p_textures.size();
	bool tex_same = !tex_changed;
	for (int i = 0; tex_same && i < p_textures.size(); i++) {
		tex_same = g.textures[i] == RID(p_textures[i]);
	}
	g.textures.clear();
	for (int i = 0; i < p_textures.size(); i++) {
		g.textures.push_back(p_textures[i]);
	}
	g.params = p_params;
	g.has_inputs = true;
	g.groups_x = (uint32_t)MAX(p_groups.x, 1);
	g.groups_y = (uint32_t)MAX(p_groups.y, 1);
	if (tex_changed) {
		g.dirty = true; // (the header declares its textures)
	} else {
		if (!tex_same) {
			g.set1 = RID(); // (the same textures: the set stays, so the params can change every frame)
		}
		if (g.b_params.is_valid() && (uint32_t)g.params.size() * 4 <= g.params_bytes) {
			RD::get_singleton()->buffer_update(g.b_params, 0, g.params.size() * 4, g.params.ptr());
		} else {
			g.dirty = true;
		}
	}
}

static void _gpu_scene_gen_counts_arrived(const Vector<uint8_t> &p_data, RID p_scene) {
	GPUSceneStorage *st = GPUSceneStorage::get_singleton();
	if (st) {
		st->gen_counts_arrived(p_data, p_scene);
	}
}

void GPUSceneStorage::gen_counts_arrived(const Vector<uint8_t> &p_data, RID p_scene) {
	Scene *s = scene_owner.get_or_null(p_scene);
	if (!s) {
		return;
	}
	for (uint32_t i = 0; i < s->generators.size() && (i + 1) * 4 <= (uint32_t)p_data.size(); i++) {
		s->generators[i].last_count = ((const uint32_t *)p_data.ptr())[i];
	}
}

void GPUSceneStorage::scene_set_params(RID p_scene, float p_lod_px, float p_shadow_lod_px) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	s->lod_px = MAX(p_lod_px, 1e-4f);
	s->shadow_lod_px = MAX(p_shadow_lod_px, 1e-4f);
}

void GPUSceneStorage::scene_set_enabled(RID p_scene, bool p_enabled) {
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL(s);
	s->enabled = p_enabled;
}

Dictionary GPUSceneStorage::scene_get_stats(RID p_scene) const {
	Dictionary d;
	Scene *s = scene_owner.get_or_null(p_scene);
	ERR_FAIL_NULL_V(s, d);
	d["instances"] = s->instance_count;
	d["capacity"] = s->output_capacity;
	d["batches"] = s->batches.size();
	d["pieces"] = s->piece_total;
	d["groups"] = s->group_count;
	d["drawn"] = s->stats[0];
	d["overflow"] = s->stats[1];
	Array per_view;
	for (uint32_t v = 0; v < MIN(s->last_view_count, (uint32_t)MAX_VIEWS); v++) {
		per_view.push_back(s->stats[2 + v]);
	}
	d["views"] = per_view;
	// the camera view per batch: [instances, triangles, commands]
	Array per_batch;
	uint64_t tris = 0;
	for (uint32_t b = 0; b < s->batch_stats.size() / 4; b++) {
		Array e;
		e.push_back(s->batch_stats[b * 4 + 0]);
		e.push_back(s->batch_stats[b * 4 + 2]);
		e.push_back(s->batch_stats[b * 4 + 3]);
		per_batch.push_back(e);
		tris += s->batch_stats[b * 4 + 2];
	}
	d["batch_views0"] = per_batch;
	d["triangles"] = tris;
	// the camera view's heaviest commands: [batch, piece, instances, triangles] (the 40 with the most triangles)
	LocalVector<Vector4i> heavy;
	for (uint32_t b = 0; b < s->batches.size() && (b + 1) * 1 <= s->batches.size(); b++) {
		const Batch &B = s->batches[b];
		const uint32_t nc = b * 4 + 3 < s->batch_stats.size() ? s->batch_stats[b * 4 + 3] : 0u;
		for (uint32_t k = 0; k < nc && (B.first_piece + k) * 5 + 4 < s->view0_commands.size(); k++) {
			const uint32_t *c = s->view0_commands.ptr() + (B.first_piece + k) * 5;
			// (which piece: the one whose first index it is)
			int piece = -1;
			for (uint32_t p = 0; p < B.piece_count; p++) {
				if (s->pieces[(B.first_piece + p) * 4 + 1] == c[2]) {
					piece = (int)p;
					break;
				}
			}
			heavy.push_back(Vector4i(b, piece, c[1], c[1] * (c[0] / 3)));
		}
	}
	heavy.sort_custom<HeavyCmp>();
	Array hv;
	for (uint32_t i = 0; i < MIN(heavy.size(), 40u); i++) {
		Array e;
		e.push_back(heavy[i].x);
		e.push_back(heavy[i].y);
		e.push_back(heavy[i].z);
		e.push_back(heavy[i].w);
		hv.push_back(e);
	}
	d["heavy_view0"] = hv;
	Array gens;
	for (const Generator &g : s->generators) {
		Dictionary e;
		e["count"] = g.last_count;
		e["capacity"] = g.capacity;
		e["error"] = g.error;
		gens.push_back(e);
	}
	d["generators"] = gens;
	d["frame"] = s->stats_frame;
	return d;
}

static void _gpu_scene_commands_arrived(const Vector<uint8_t> &p_data, RID p_scene) {
	GPUSceneStorage *st = GPUSceneStorage::get_singleton();
	if (st) {
		st->commands_arrived(p_data, p_scene);
	}
}

void GPUSceneStorage::commands_arrived(const Vector<uint8_t> &p_data, RID p_scene) {
	Scene *s = scene_owner.get_or_null(p_scene);
	if (!s) {
		return;
	}
	s->view0_commands.resize(p_data.size() / 4);
	if (p_data.size()) {
		memcpy(s->view0_commands.ptr(), p_data.ptr(), (p_data.size() / 4) * 4);
	}
}

static void _gpu_scene_segments_arrived(const Vector<uint8_t> &p_data, RID p_scene) {
	GPUSceneStorage *st = GPUSceneStorage::get_singleton();
	if (st) {
		st->segments_arrived(p_data, p_scene);
	}
}

void GPUSceneStorage::segments_arrived(const Vector<uint8_t> &p_data, RID p_scene) {
	Scene *s = scene_owner.get_or_null(p_scene);
	if (!s) {
		return;
	}
	// (the first batch_count segments: the camera view's)
	const uint32_t n = MIN((uint32_t)p_data.size() / 16, (uint32_t)s->batches.size());
	s->batch_stats.resize(n * 4);
	if (n) {
		memcpy(s->batch_stats.ptr(), p_data.ptr(), n * 16);
	}
}

static void _gpu_scene_stats_arrived(const Vector<uint8_t> &p_data, RID p_scene) {
	GPUSceneStorage *st = GPUSceneStorage::get_singleton();
	if (st) {
		st->stats_arrived(p_data, p_scene);
	}
}

void GPUSceneStorage::stats_arrived(const Vector<uint8_t> &p_data, RID p_scene) {
	Scene *s = scene_owner.get_or_null(p_scene);
	if (!s) {
		return;
	}
	s->stats_pending = false;
	const int n = MIN(p_data.size() / 4, 2 + MAX_VIEWS);
	memcpy(s->stats, p_data.ptr(), n * 4);
	s->stats_frame = s->frames;
}

void GPUSceneStorage::_update_sets(Scene *s) {
	if (!s->sets_dirty) {
		for (int m = 0; m < MODE_MAX; m++) {
			if (!RD::get_singleton()->uniform_set_is_valid(s->uniform_sets[m])) {
				s->sets_dirty = true;
			}
		}
		if (!s->sets_dirty) {
			return;
		}
	}
	if (s->b_groups.is_null()) {
		s->b_groups = _storage(Vector<uint8_t>(), 32);
	}
	if (s->b_archetypes.is_null()) {
		s->b_archetypes = _storage(Vector<uint8_t>(), 32);
		s->b_levels = _storage(Vector<uint8_t>(), 64);
		s->b_draws = _storage(Vector<uint8_t>(), 16);
	}
	if (s->b_occ.is_null()) {
		s->b_occ = _storage(Vector<uint8_t>(), sizeof(GPUOcclusion));
	}
	if (s->b_hzb.is_null()) {
		s->hzb_capacity = 4096;
		s->b_hzb = _storage(Vector<uint8_t>(), s->hzb_capacity * 4);
	}
	if (s->b_stamps.is_null() || s->stamp_capacity < s->instance_capacity + s->src_total) {
		_free_buffer(s->b_stamps);
		_free_buffer(s->b_picks);
		s->stamp_capacity = MAX(s->instance_capacity + s->src_total, 1024u);
		s->b_stamps = _storage(Vector<uint8_t>(), s->stamp_capacity * 4);
		s->b_picks = _storage(Vector<uint8_t>(), s->stamp_capacity * 8);
	}
	if (s->b_gen_counts.is_null()) {
		s->b_gen_counts = _storage(Vector<uint8_t>(), 16, true);
	}
	{
		const uint32_t need = MAX(1u, (s->instance_capacity + CHUNK - 1) / CHUNK);
		if (s->b_chunks.is_null() || s->chunk_capacity < need) {
			_free_buffer(s->b_chunks);
			_free_buffer(s->b_chunk_vis);
			_free_buffer(s->b_dirty);
			s->chunk_capacity = need;
			s->b_chunks = _storage(Vector<uint8_t>(), need * 32);
			s->b_chunk_vis = _storage(Vector<uint8_t>(), need * 4);
			s->b_dirty = _storage(Vector<uint8_t>(), need * 4);
			// (every chunk re-bounded: the new buffer holds none)
			s->dirty_chunks.clear();
			s->dirty_mark.resize(need);
			for (uint32_t c = 0; c < need; c++) {
				s->dirty_mark[c] = 1;
				s->dirty_chunks.push_back(c);
			}
		}
	}
	RID bufs[22] = { s->b_instances, s->b_archetypes, s->b_levels, s->b_draws, s->b_pieces, s->b_groups, s->b_batches, s->b_views,
		s->b_counts, s->b_segments, s->b_commands, s->b_draw_counts, s->b_output, s->b_stats, s->b_occ, s->b_hzb, s->b_stamps,
		s->b_picks, s->b_gen_counts, s->b_chunks, s->b_chunk_vis, s->b_dirty };
	Vector<RD::Uniform> uniforms;
	for (int i = 0; i < 22; i++) {
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		u.binding = i;
		u.append_id(bufs[i]);
		uniforms.push_back(u);
	}
	for (int m = 0; m < MODE_MAX; m++) {
		if (s->uniform_sets[m].is_valid() && RD::get_singleton()->uniform_set_is_valid(s->uniform_sets[m])) {
			RD::get_singleton()->free_rid(s->uniform_sets[m]);
		}
		s->uniform_sets[m] = RD::get_singleton()->uniform_set_create(uniforms, shaders[m], 0);
	}
	s->sets_dirty = false;
}

void GPUSceneStorage::select(RID p_scenario, const LocalVector<View> &p_views, const Occlusion &p_occlusion) {
	if (gpu_scenes.is_empty() || p_views.is_empty()) {
		return;
	}
	RD *rd = RD::get_singleton();
	for (const RID &rid : gpu_scenes) {
		Scene *s = scene_owner.get_or_null(rid);
		if (!s || !s->enabled || s->scenario != p_scenario || s->batches.is_empty() || (s->instance_count == 0 && s->src_total == 0) || s->b_instances.is_null()) {
			continue;
		}
		_ensure_shader();
		if (s->tables_dirty) {
			_rebuild_tables(s);
			MeshStorage *ms = MeshStorage::get_singleton();
			for (uint32_t i = 0; i < s->batches.size(); i++) {
				if (ms->owns_multimesh(s->batches[i].multimesh)) {
					ms->_multimesh_set_gpu_scene(s->batches[i].multimesh, rid, s->batches[i].surface, i, s->b_output);
				}
			}
		}
		if (s->stamp_capacity < s->instance_capacity + s->src_total || s->chunk_capacity * CHUNK < s->instance_capacity) {
			s->sets_dirty = true; // (the per-instance stamps and the chunks grow with the instances)
		}
		// the camera's occlusion buffer: grown if need be before the sets are made
		uint32_t occ_mips = 0;
		if (p_occlusion.data && p_occlusion.sizes && p_occlusion.sizes->size() && !p_views[0].shadow) {
			const uint32_t n = p_occlusion.data->size();
			if (n > s->hzb_capacity) {
				_free_buffer(s->b_hzb);
				s->hzb_capacity = n;
				s->b_hzb = _storage(Vector<uint8_t>(), n * 4);
				s->sets_dirty = true;
			}
			occ_mips = MIN(p_occlusion.sizes->size(), 16u);
		}
		_update_sets(s);
		if (occ_mips > 0) {
			GPUOcclusion go = {};
			const Projection view = Projection(p_occlusion.cam.affine_inverse());
			for (int c = 0; c < 4; c++) {
				for (int r = 0; r < 4; r++) {
					go.view[c * 4 + r] = view.columns[c][r];
					go.proj[c * 4 + r] = p_occlusion.proj.columns[c][r];
				}
			}
			go.cam[0] = p_occlusion.cam.origin.x;
			go.cam[1] = p_occlusion.cam.origin.y;
			go.cam[2] = p_occlusion.cam.origin.z;
			go.cam[3] = p_occlusion.proj.get_z_near();
			uint32_t ofs = 0;
			for (uint32_t m = 0; m < occ_mips; m++) {
				const Size2i sz = (*p_occlusion.sizes)[m];
				go.mips[m][0] = ofs;
				go.mips[m][1] = sz.x;
				go.mips[m][2] = sz.y;
				ofs += sz.x * sz.y;
			}
			rd->buffer_update(s->b_occ, 0, sizeof(GPUOcclusion), &go);
			rd->buffer_update(s->b_hzb, 0, MIN(ofs, p_occlusion.data->size()) * 4, p_occlusion.data->ptr());
		}

		const uint32_t nv = MIN(p_views.size(), (uint32_t)MAX_VIEWS);
		// the views, and which batches each draws
		GPUView gv[MAX_VIEWS];
		memset(gv, 0, sizeof(gv));
		uint32_t shadow_views = 0, camera_views = 0;
		for (uint32_t v = 0; v < nv; v++) {
			const View &w = p_views[v];
			for (uint32_t k = 0; k < w.plane_count && k < 6; k++) {
				gv[v].planes[k][0] = w.planes[k].normal.x;
				gv[v].planes[k][1] = w.planes[k].normal.y;
				gv[v].planes[k][2] = w.planes[k].normal.z;
				gv[v].planes[k][3] = w.planes[k].d;
			}
			gv[v].eye[0] = w.eye.x;
			gv[v].eye[1] = w.eye.y;
			gv[v].eye[2] = w.eye.z;
			gv[v].eye[3] = w.orthogonal ? 1.0f : 0.0f;
			gv[v].lod[0] = w.pixels;
			gv[v].lod[1] = w.shadow ? s->shadow_lod_px : s->lod_px;
			gv[v].lod[2] = (float)MIN(w.plane_count, 6u);
			(w.shadow ? shadow_views : camera_views) |= 1u << v;
		}
		rd->buffer_update(s->b_views, 0, sizeof(GPUView) * nv, gv);
		LocalVector<uint32_t> bt;
		uint32_t any_view = 0;
		bt.resize(s->batches.size() * 4);
		for (uint32_t b = 0; b < s->batches.size(); b++) {
			const Batch &B = s->batches[b];
			bt[b * 4 + 0] = B.first_piece;
			bt[b * 4 + 1] = B.piece_count;
			bt[b * 4 + 2] = (B.shadow_mode != 2 ? camera_views : 0u) | (B.shadow_mode != 0 ? shadow_views : 0u);
			any_view |= bt[b * 4 + 2];
			bt[b * 4 + 3] = 0;
		}
		rd->buffer_update(s->b_batches, 0, bt.size() * 4, bt.ptr());
		rd->buffer_clear(s->b_counts, 0, ((nv * s->piece_total * 4) + 15u) & ~15u);
		rd->buffer_clear(s->b_stats, 0, ((2 + MAX_VIEWS) * 4 + 15u) & ~15u);

		PushConstant pc = {};
		pc.instance_count = s->instance_count;
		pc.view_count = nv;
		pc.piece_total = s->piece_total;
		pc.batch_count = s->batches.size();
		pc.capacity = s->output_capacity;
		pc.group_count = s->group_count;
		pc.frame = ++s->occlusion_frame;
		pc.occlusion = occ_mips;
		pc.view_mask = any_view;
		const uint32_t segs = nv * s->batches.size();
		const uint32_t groups_inst = (s->instance_count + 63) / 64;

		// (the chunks to re-bound, listed for MODE_BOUNDS)
		const uint32_t n_dirty = s->dirty_chunks.size();
		if (n_dirty) {
			rd->buffer_update(s->b_dirty, 0, n_dirty * 4, s->dirty_chunks.ptr());
			for (uint32_t c : s->dirty_chunks) {
				s->dirty_mark[c] = 0;
			}
			s->dirty_chunks.clear();
		}
		// (the generators made ready and their counters cleared before the list: no buffer work inside it)
		bool gens_on = s->generators.size() && !p_views[0].shadow;
		if (gens_on) {
			rd->buffer_clear(s->b_gen_counts, 0, ((s->generators.size() * 4) + 15u) & ~15u);
			for (Generator &g : s->generators) {
				g.ready = _gen_prepare(s, g);
			}
		}
		RD::ComputeListID cl = rd->compute_list_begin();
		{
			const uint32_t n_chunks = (s->instance_count + CHUNK - 1) / CHUNK;
			PushConstant cp = pc;
			if (n_dirty) {
				cp.pad0 = n_dirty;
				rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_BOUNDS]);
				rd->compute_list_bind_uniform_set(cl, s->uniform_sets[MODE_BOUNDS], 0);
				rd->compute_list_set_push_constant(cl, &cp, sizeof(PushConstant));
				rd->compute_list_dispatch(cl, (n_dirty + 63) / 64, 1, 1);
				rd->compute_list_add_barrier(cl);
			}
			rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_CHUNKS]);
			rd->compute_list_bind_uniform_set(cl, s->uniform_sets[MODE_CHUNKS], 0);
			rd->compute_list_set_push_constant(cl, &cp, sizeof(PushConstant));
			rd->compute_list_dispatch(cl, (n_chunks + 63) / 64, 1, 1);
			rd->compute_list_add_barrier(cl);
		}
		// the sources: their instances for this frame, in their own regions of the instance buffer
		bool any_src = false;
		if (gens_on) {
			for (Generator &g : s->generators) {
				if (!g.is_source || !g.ready) {
					continue;
				}
				struct GenPush {
					uint32_t view, base, capacity, counter, frame, pad0, pad1, pad2;
				} gp = { 0, g.base, g.capacity, (uint32_t)(&g - s->generators.ptr()), (uint32_t)s->frames, 0, 0, 0 };
				rd->compute_list_bind_compute_pipeline(cl, g.pipeline);
				rd->compute_list_bind_uniform_set(cl, g.set0, 0);
				if (g.set1.is_valid()) {
					rd->compute_list_bind_uniform_set(cl, g.set1, 1);
				}
				rd->compute_list_set_push_constant(cl, &gp, sizeof(GenPush));
				rd->compute_list_dispatch(cl, g.groups_x, g.groups_y, 1);
				any_src = true;
			}
			if (any_src) {
				rd->compute_list_add_barrier(cl);
			}
		}
		struct Step {
			Mode mode;
			uint32_t groups;
		} steps[] = { { MODE_COUNT, groups_inst }, { MODE_SCAN, segs }, { MODE_TOP, 1 }, { MODE_EMIT, segs }, { MODE_WRITE, groups_inst } };
		for (uint32_t k = 0; k < 5; k++) {
			if (k > 0) {
				rd->compute_list_add_barrier(cl);
			}
			rd->compute_list_bind_compute_pipeline(cl, pipelines[steps[k].mode]);
			rd->compute_list_bind_uniform_set(cl, s->uniform_sets[steps[k].mode], 0);
			rd->compute_list_set_push_constant(cl, &pc, sizeof(PushConstant));
			// (a dispatch's x is at most 65535 groups: the instance passes span y too)
			uint32_t gx = steps[k].groups, gy = 1;
			if (gx > 65535u) {
				gy = (gx + 65534u) / 65535u;
				gx = 65535u;
			}
			if (gx > 0) {
				rd->compute_list_dispatch(cl, gx, gy, 1);
			}
			// (the instance passes over the sources' regions too: pad0 the source + 1, pad1 its first instance, pad2 its size)
			if (any_src && (steps[k].mode == MODE_COUNT || steps[k].mode == MODE_WRITE)) {
				for (uint32_t gi = 0; gi < s->generators.size(); gi++) {
					const Generator &g = s->generators[gi];
					if (!g.is_source || !g.ready) {
						continue;
					}
					PushConstant sp = pc;
					sp.pad0 = gi + 1;
					sp.pad1 = g.base;
					sp.pad2 = g.capacity;
					rd->compute_list_set_push_constant(cl, &sp, sizeof(PushConstant));
					rd->compute_list_dispatch(cl, g.capacity / 64, 1, 1);
				}
			}
		}
		// the generators: the camera's view (view 0), each into its own region, then its batch's command from its count
		bool any_gen = false;
		if (gens_on) {
			for (Generator &g : s->generators) {
				if (!g.ready || g.is_source) {
					continue;
				}
				if (!any_gen) {
					rd->compute_list_add_barrier(cl);
					any_gen = true;
				}
				struct GenPush {
					uint32_t view, base, capacity, counter, frame, pad0, pad1, pad2;
				} gp = { 0, g.base, g.capacity, (uint32_t)(&g - s->generators.ptr()), (uint32_t)s->frames, 0, 0, 0 };
				rd->compute_list_bind_compute_pipeline(cl, g.pipeline);
				rd->compute_list_bind_uniform_set(cl, g.set0, 0);
				if (g.set1.is_valid()) {
					rd->compute_list_bind_uniform_set(cl, g.set1, 1);
				}
				rd->compute_list_set_push_constant(cl, &gp, sizeof(GenPush));
				rd->compute_list_dispatch(cl, g.groups_x, g.groups_y, 1);
			}
			if (any_gen) {
				rd->compute_list_add_barrier(cl);
				for (uint32_t gi = 0; gi < s->generators.size(); gi++) {
					const Generator &g = s->generators[gi];
					if (!g.ready || g.is_source) {
						continue;
					}
					// (MODE_GEN_EMIT reads its fields from the push constant: instance_count the counter, capacity the
					// region's size, group_count the global piece, frame the region's first slot, occlusion the batch)
					PushConstant ge = pc;
					ge.instance_count = gi;
					ge.capacity = g.capacity;
					ge.group_count = s->batches[g.batch].first_piece + g.piece;
					ge.frame = g.base;
					ge.occlusion = g.batch;
					rd->compute_list_bind_compute_pipeline(cl, pipelines[MODE_GEN_EMIT]);
					rd->compute_list_bind_uniform_set(cl, s->uniform_sets[MODE_GEN_EMIT], 0);
					rd->compute_list_set_push_constant(cl, &ge, sizeof(PushConstant));
					rd->compute_list_dispatch(cl, 1, 1, 1);
				}
			}
		}
		rd->compute_list_end();
		s->last_view_count = nv;
		s->frames++;
		if (!s->stats_pending && s->frames % 30 == 0) {
			s->stats_pending = true;
			rd->buffer_get_data_async(s->b_stats, callable_mp_static(&_gpu_scene_stats_arrived).bind(rid));
			rd->buffer_get_data_async(s->b_segments, callable_mp_static(&_gpu_scene_segments_arrived).bind(rid), 0, s->batches.size() * 16);
			rd->buffer_get_data_async(s->b_commands, callable_mp_static(&_gpu_scene_commands_arrived).bind(rid), 0, s->piece_total * COMMAND_BYTES);
			if (s->generators.size()) {
				rd->buffer_get_data_async(s->b_gen_counts, callable_mp_static(&_gpu_scene_gen_counts_arrived).bind(rid), 0, ((s->generators.size() * 4) + 15u) & ~15u);
			}
		}
	}
}

bool GPUSceneStorage::get_draw(RID p_scene, uint32_t p_batch, uint32_t p_view, RID &r_commands, uint32_t &r_offset, RID &r_count, uint32_t &r_count_offset, uint32_t &r_max_draws) const {
	Scene *s = scene_owner.get_or_null(p_scene);
	if (!s || !s->enabled || p_batch >= s->batches.size() || s->last_view_count == 0 || s->b_commands.is_null()) {
		return false;
	}
	const uint32_t v = p_view < s->last_view_count ? p_view : 0u;
	const Batch &b = s->batches[p_batch];
	r_commands = s->b_commands;
	r_offset = (v * s->piece_total + b.first_piece) * COMMAND_BYTES;
	r_count = s->b_draw_counts;
	r_count_offset = (v * s->batches.size() + p_batch) * 4;
	r_max_draws = b.piece_count;
	return true;
}
