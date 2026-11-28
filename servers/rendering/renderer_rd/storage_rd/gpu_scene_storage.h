/**************************************************************************/
/*  gpu_scene_storage.h                                                   */
/**************************************************************************/
// The GPU scene: instances kept in video memory whose level of detail and visibility the GPU picks, every frame, for
// every view the frame draws (the camera and each shadow pass), by each level's measured error on screen. Nothing is
// rebuilt on the CPU when the camera moves.
//
//   batch      one MultiMesh (TRANSFORM_3D + custom data, a mesh of one surface: one material) whose instances and
//              indirect draws the scene writes: its mesh holds many "pieces" (index ranges: a module's level), each
//              drawn as its own command of a multi-draw with its own instances. shadow_mode: 0 the camera only, 1 the
//              camera and shadows, 2 shadows only (it must match the batch's instance's cast shadows setting).
//   archetype  a model: a bounding sphere and a chain of levels, each with its measured error (m; level 0 the
//              original) and its draws (batch, piece), optionally a local transform; a level with no draws draws
//              nothing (the model vanishing where its size is under the error threshold).
//   instance   a transform (3x4 rows, a MultiMesh's layout), custom data, its archetype, its group, flags.
//   group      a world sphere, an error and a parent: where the group's error is under the threshold in a view it is
//              collapsed: its ordinary members aren't drawn, its stand-ins (flag STANDIN) are. Groups nest (a block over
//              its buildings).
//
// The rule, per view: an instance takes the coarsest level whose error is under `lod_px` pixels there, the pixels
// worked out from the view's own projection (so a narrow field of view, binoculars or a scope, is simply a view with
// a larger scale) and the instance's distance (orthographic shadow views: the atlas's pixels a metre).
//
// Every frame, before the scene's passes are drawn: counts per (view, piece), a scan to each segment's first instance
// in one shared output buffer, compacted indirect commands with their count, then the instances written out. Each pass
// draws a batch with draw_list_draw_indexed_indirect_count over its own view's commands.
#pragma once

#include "core/templates/local_vector.h"
#include "core/templates/rid_owner.h"
#include "core/variant/dictionary.h"
#include "servers/rendering/renderer_rd/shaders/gpu_scene.glsl.gen.h"
#include "servers/rendering/rendering_device.h"

namespace RendererRD {

class GPUSceneStorage {
public:
	enum {
		MAX_VIEWS = 16,
		INSTANCE_BYTES = 80,
		CHUNK = 256,
		OUTPUT_BYTES = 64,
		COMMAND_BYTES = 20,
	};
	enum Flags {
		FLAG_DISABLED = 1,
		FLAG_STANDIN = 2,
	};

	// The camera's occlusion buffer this frame (RendererSceneOcclusionCull: distances from the camera, each mip the
	// farthest of the four below; null data: none).
	struct Occlusion {
		const LocalVector<float> *data = nullptr;
		const LocalVector<Size2i> *sizes = nullptr;
		Transform3D cam;
		Projection proj;
	};

	// One view of a frame (filled by the renderer).
	struct View {
		Plane planes[6];
		uint32_t plane_count = 0;
		Vector3 eye;
		bool orthogonal = false;
		float pixels = 1.0; // pixels a metre at unit distance (orthographic: a metre)
		bool shadow = false;
	};

private:
	static GPUSceneStorage *singleton;

	enum Mode {
		MODE_COUNT,
		MODE_SCAN,
		MODE_TOP,
		MODE_EMIT,
		MODE_WRITE,
		MODE_GEN_EMIT,
		MODE_BOUNDS,
		MODE_CHUNKS,
		MODE_MAX
	};

	GpuSceneShaderRD shader;
	RID shader_version;
	RID shaders[MODE_MAX];
	RID pipelines[MODE_MAX];

	struct PushConstant {
		uint32_t instance_count;
		uint32_t view_count;
		uint32_t piece_total;
		uint32_t batch_count;
		uint32_t capacity;
		uint32_t group_count;
		uint32_t frame;
		uint32_t occlusion; // mips in the occlusion buffer (0: none)
		uint32_t view_mask;
		uint32_t pad0;
		uint32_t pad1;
		uint32_t pad2;
	};

	struct GPUOcclusion {
		float view[16]; // the camera's inverse (world -> view), column-major
		float proj[16];
		float cam[4]; // position, near
		uint32_t mips[16][4]; // offset, width, height
	};

	struct GPUView {
		float planes[6][4];
		float eye[4];
		float lod[4];
		float pad[4];
	};

	struct Batch {
		RID multimesh;
		uint32_t surface = 0;
		uint32_t first_piece = 0;
		uint32_t piece_count = 0;
		int shadow_mode = 0;
	};

	// A generator: a compute kernel (the game's GLSL after the header gen_header() writes) emitting instances into its
	// batch for the camera's view, into its own region of the output (past the selection's).
	struct Generator {
		bool is_source = false; // (no batch: it writes instances, before the selection)
		bool source_kind() const { return is_source; }
		uint32_t batch = 0;
		uint32_t piece = 0;
		uint32_t capacity = 0;
		uint32_t base = 0; // (its first output slot; a source's first instance)
		String source;
		String error;
		RID shader, pipeline;
		LocalVector<RID> textures; // (RenderingServer texture RIDs)
		Vector<float> params;
		uint32_t groups_x = 1, groups_y = 1;
		RID b_params;
		uint32_t params_bytes = 0;
		RID set0, set1;
		bool dirty = true;
		bool has_inputs = false; // (it compiles once the game has given its inputs: the header declares its textures)
		bool ready = false;      // (prepared this frame)
		uint32_t last_count = 0;
	};

	struct Scene {
		RID scenario;
		bool enabled = true;
		float lod_px = 0.25;
		float shadow_lod_px = 1.0;

		LocalVector<Batch> batches;
		LocalVector<uint32_t> pieces; // 4 a piece: index count, first index, vertex offset, batch
		uint32_t piece_total = 0;

		uint32_t instance_count = 0;
		uint32_t instance_capacity = 0;
		uint32_t output_capacity = 65536;
		uint32_t group_count = 0;

		RID b_instances, b_archetypes, b_levels, b_draws, b_pieces, b_groups, b_batches, b_views;
		RID b_counts, b_segments, b_commands, b_draw_counts, b_output, b_stats;
		RID b_occ, b_hzb, b_stamps, b_picks;
		LocalVector<Generator> generators;
		RID b_gen_counts;
		// the chunks (CHUNK instances each): bounds (sphere, the farthest drawn), each frame's views wanting them, the
		// chunks to re-bound
		RID b_chunks, b_chunk_vis, b_dirty;
		uint32_t chunk_capacity = 0;
		LocalVector<uint32_t> dirty_chunks;
		LocalVector<uint8_t> dirty_mark;
		uint32_t src_total = 0; // (the instances the sources own, past instance_capacity)
		uint32_t gen_total = 0; // (the output slots the generators own, past output_capacity)
		uint32_t hzb_capacity = 0;
		uint32_t stamp_capacity = 0;
		uint32_t occlusion_frame = 100;
		RID uniform_sets[MODE_MAX];
		bool sets_dirty = true;
		bool tables_dirty = true; // pieces / batches changed: the per (view, piece) buffers re-made

		// the last selection's numbers (read back now and then)
		uint32_t stats[2 + MAX_VIEWS] = {};
		uint64_t stats_frame = 0;
		bool stats_pending = false;
		uint64_t frames = 0;
		uint32_t last_view_count = 0;
		LocalVector<uint32_t> batch_stats; // (the camera view's segments: instances, first, triangles, commands)
		LocalVector<uint32_t> view0_commands; // (the camera view's commands, read back now and then: debugging)
	};

	mutable RID_Owner<Scene, true> scene_owner;

	void _ensure_shader();
	void _free_buffer(RID &p_buffer);
	RID _storage(const Vector<uint8_t> &p_data, uint32_t p_min_size = 16, bool p_indirect = false);
	void _rebuild_tables(Scene *p_scene);
	void _update_sets(Scene *p_scene);
	void _realloc_output(Scene *p_scene, RID p_rid);
	void _realloc_instances(Scene *p_scene, uint32_t p_capacity);
	bool _gen_prepare(Scene *p_scene, Generator &p_gen);
	static String gen_header(int p_textures, bool p_source);

public:
	static GPUSceneStorage *get_singleton() { return singleton; }

	GPUSceneStorage();
	~GPUSceneStorage();

	RID scene_allocate();
	void scene_initialize(RID p_rid);
	bool owns_scene(RID p_rid) const { return scene_owner.owns(p_rid); }
	void scene_free(RID p_rid);

	void scene_set_scenario(RID p_scene, RID p_scenario);
	int scene_add_batch(RID p_scene, RID p_multimesh, const Vector<int32_t> &p_pieces, int p_shadow_mode, int p_surface = 0);
	void scene_set_archetypes(RID p_scene, const Vector<float> &p_spheres, const Vector<int32_t> &p_archetype_levels, const Vector<float> &p_level_data, const Vector<int32_t> &p_level_draws, const Vector<int32_t> &p_draws);
	void scene_set_instances(RID p_scene, int p_first, const Vector<float> &p_data, const Vector<int32_t> &p_meta);
	void scene_set_instance_count(RID p_scene, int p_count);
	void scene_set_groups(RID p_scene, const Vector<float> &p_data, const Vector<int32_t> &p_parents);
	void scene_set_capacity(RID p_scene, int p_instances);
	int scene_add_generator(RID p_scene, int p_batch, int p_piece, const String &p_source, int p_capacity);
	void scene_set_generator_source(RID p_scene, int p_generator, const String &p_source);
	void scene_set_generator_inputs(RID p_scene, int p_generator, const TypedArray<RID> &p_textures, const Vector<float> &p_params, const Vector2i &p_groups);
	void gen_counts_arrived(const Vector<uint8_t> &p_data, RID p_scene);
	void scene_set_params(RID p_scene, float p_lod_px, float p_shadow_lod_px);
	void scene_set_enabled(RID p_scene, bool p_enabled);
	Dictionary scene_get_stats(RID p_scene) const;
	void stats_arrived(const Vector<uint8_t> &p_data, RID p_scene); // (the stats' async readback)
	void segments_arrived(const Vector<uint8_t> &p_data, RID p_scene);
	void commands_arrived(const Vector<uint8_t> &p_data, RID p_scene);

	// The renderer: before a scene's passes, every GPU scene of that scenario selects for these views (view 0 the
	// camera's, 1.. the shadow passes'), then each pass draws its batches from its view's commands.
	void select(RID p_scenario, const LocalVector<View> &p_views, const Occlusion &p_occlusion = Occlusion());
	// The draw of a batch's multimesh in a view: false if it isn't a GPU scene's (or not selected this frame).
	bool get_draw(RID p_scene, uint32_t p_batch, uint32_t p_view, RID &r_commands, uint32_t &r_offset, RID &r_count, uint32_t &r_count_offset, uint32_t &r_max_draws) const;
};

} // namespace RendererRD
