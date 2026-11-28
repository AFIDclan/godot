#[compute]

#version 450

#VERSION_DEFINES

// The GPU scene's selection (servers/rendering/renderer_rd/storage_rd/gpu_scene_storage.h): for every view of a
// frame (the camera, each shadow pass) every instance's level of detail is picked by its measured error on screen and
// appended to that level's draws, all on the GPU. Modes, one dispatch each, in order:
//   MODE_COUNT  a thread per instance: count the draws of its level per (view, piece)
//   MODE_SCAN   a workgroup per segment (view, batch): the segment's instance total
//   MODE_TOP    one workgroup: each segment's first instance in the shared output buffer
//   MODE_EMIT   a workgroup per segment: its compacted indirect commands, their count, each piece's write cursor
//   MODE_WRITE  a thread per instance: the same choices again, written out (transform x the level's local, custom)

#if defined(MODE_GEN_EMIT)
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
#elif defined(MODE_BOUNDS) || defined(MODE_CHUNKS)
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
#elif defined(MODE_SCAN) || defined(MODE_TOP) || defined(MODE_EMIT)
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
#else
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
#endif

#define MAX_VIEWS 16
#define FLAG_DISABLED 1u
#define FLAG_STANDIN 2u
#define NO_GROUP 0xFFFFFFFFu

struct Instance {
	vec4 xf[3]; // rows of the 3x4 transform (a MultiMesh's layout)
	vec4 custom;
	uint archetype;
	uint group;
	uint flags;
	uint pad;
};

struct Archetype {
	vec4 sphere; // local centre, radius
	uint first_level;
	uint level_count;
	uint flags;
	uint pad;
};

struct Level {
	float error; // metres
	uint first_draw;
	uint draw_count;
	uint has_local;
	vec4 local[3];
};

struct Piece {
	uint index_count;
	uint first_index;
	int vertex_offset;
	uint batch;
};

struct Group {
	vec4 sphere; // world centre, radius
	float error;
	uint parent;
	uint pad0;
	uint pad1;
};

struct Batch {
	uint first_piece;
	uint piece_count;
	uint view_mask;
	uint pad;
};

struct View {
	vec4 planes[6]; // xyz outward normal, w distance: outside where dot(n, p) - w > radius
	vec4 eye; // xyz eye position, w: 1 orthographic
	vec4 lod; // x: pixels a metre at unit distance (or a metre, orthographic), y: the error threshold (pixels), z: planes used
	vec4 pad;
};

layout(set = 0, binding = 0, std430) restrict readonly buffer Instances {
	Instance data[];
}
instances;

layout(set = 0, binding = 1, std430) restrict readonly buffer Archetypes {
	Archetype data[];
}
archetypes;

layout(set = 0, binding = 2, std430) restrict readonly buffer Levels {
	Level data[];
}
levels;

layout(set = 0, binding = 3, std430) restrict readonly buffer Draws {
	uint data[]; // the global piece of each level's draw
}
draws;

layout(set = 0, binding = 4, std430) restrict readonly buffer Pieces {
	Piece data[];
}
pieces;

layout(set = 0, binding = 5, std430) restrict readonly buffer Groups {
	Group data[];
}
groups;

layout(set = 0, binding = 6, std430) restrict readonly buffer Batches {
	Batch data[];
}
batches;

layout(set = 0, binding = 7, std430) restrict readonly buffer Views {
	View data[];
}
views;

// per (view, global piece): MODE_COUNT's counts; MODE_EMIT turns them into write cursors (first instance)
layout(set = 0, binding = 8, std430) restrict buffer Counts {
	uint data[];
}
counts;

// per segment (view * batch_count + batch): x instance total, y first instance (MODE_TOP), z triangles, w commands
layout(set = 0, binding = 9, std430) restrict buffer Segments {
	uvec4 data[];
}
segments;

// per (view, global piece): indirect commands (index count, instance count, first index, vertex offset, first instance),
// compacted to the front of each segment's range
layout(set = 0, binding = 10, std430) restrict buffer Commands {
	uint data[];
}
commands;

// per segment: the number of commands drawn
layout(set = 0, binding = 11, std430) restrict buffer DrawCounts {
	uint data[];
}
draw_counts;

layout(set = 0, binding = 12, std430) restrict buffer Output {
	vec4 data[]; // 4 a written instance: the transform's rows, custom
}
outputs;

// x: instances drawn (all views), y: overflowed (instances that didn't fit), z..: per view drawn
layout(set = 0, binding = 13, std430) restrict buffer Stats {
	uint data[];
}
stats;

// the camera's occlusion buffer this frame (RendererSceneOcclusionCull's: distances from the camera, a mip the
// farthest of the four below)
layout(set = 0, binding = 14, std430) restrict readonly buffer Occlusion {
	mat4 view;
	mat4 proj;
	vec4 cam; // position, near
	uvec4 mips[16]; // offset, width, height
}
occ;

layout(set = 0, binding = 15, std430) restrict readonly buffer HZB {
	float data[];
}
hzb;

// per instance: the last frame it was seen by the camera (occlusion's timeout: the raster is jittered)
layout(set = 0, binding = 16, std430) restrict buffer Stamps {
	uint data[];
}
stamps;

// per instance: MODE_COUNT's picks, 4 bits a view (0 none, else the level + 1; x views 0-7, y views 8-15), which
// MODE_WRITE reads instead of working them out again
layout(set = 0, binding = 17, std430) restrict buffer Picks {
	uvec2 data[];
}
picks;

// per generator: the instances it emitted this frame (MODE_GEN_EMIT)
layout(set = 0, binding = 18, std430) restrict buffer GenCounts {
	uint data[];
}
gen_counts;

#define CHUNK 256u

// per chunk (CHUNK consecutive instances): a sphere round all of them, the farthest drawn (the largest error of their
// "gone" levels x scale: 1e30 if any never goes), 0, 0
struct Chunk {
	vec4 sphere;
	float gone;
	uint live;
	uint pad0;
	uint pad1;
};

layout(set = 0, binding = 19, std430) restrict buffer Chunks {
	Chunk data[];
}
chunks;

// per chunk: the views wanting it this frame (MODE_CHUNKS; a bit a view)
layout(set = 0, binding = 20, std430) restrict buffer ChunkVis {
	uint data[];
}
chunk_vis;

// the chunks to re-bound (MODE_BOUNDS: params.pad0 of them)
layout(set = 0, binding = 21, std430) restrict readonly buffer Dirty {
	uint data[];
}
dirty;

layout(push_constant, std430) uniform Params {
	uint instance_count;
	uint view_count;
	uint piece_total;
	uint batch_count;
	uint capacity;
	uint group_count;
	uint frame;
	uint occlusion; // mips in the occlusion buffer (0: none)
	uint view_mask; // the views any batch draws in (the rest aren't picked for at all)
	uint pad0;      // (MODE_BOUNDS: the dirty chunks; MODE_COUNT / MODE_WRITE: a source + 1, 0 the set instances)
	uint pad1;      // (a source's first instance)
	uint pad2;      // (a source's region)
}
params;

#define OCCLUSION_TIMEOUT 9u

#if defined(MODE_COUNT) || defined(MODE_WRITE)

float view_scale(View v, vec3 c, float r) {
	// pixels a metre of error covers there
	if (v.eye.w > 0.5) {
		return v.lod.x;
	}
	return v.lod.x / max(distance(v.eye.xyz, c) - r, 0.05);
}

bool in_view(View v, vec3 c, float r) {
	uint n = uint(v.lod.z);
	for (uint i = 0u; i < n; i++) {
		if (dot(v.planes[i].xyz, c) - v.planes[i].w > r) {
			return false;
		}
	}
	return true;
}

bool group_collapsed(uint g, View v) {
	Group gr = groups.data[g];
	return gr.error * view_scale(v, gr.sphere.xyz, gr.sphere.w) <= v.lod.y;
}

// Whether the instance draws at all in this view, by its groups: an ordinary one only where none of its groups is
// collapsed; a stand-in only where its own group is and none above it.
bool group_allows(Instance inst, View v) {
	uint g = inst.group;
	if (g == NO_GROUP || g >= params.group_count) {
		return true;
	}
	bool standin = (inst.flags & FLAG_STANDIN) != 0u;
	if (standin) {
		if (!group_collapsed(g, v)) {
			return false;
		}
		g = groups.data[g].parent;
	}
	for (uint k = 0u; k < 8u && g != NO_GROUP && g < params.group_count; k++) {
		if (group_collapsed(g, v)) {
			return false;
		}
		g = groups.data[g].parent;
	}
	return true;
}

// Whether the camera's occlusion buffer hides the sphere (Godot's own test: RendererSceneOcclusionCull::HZBuffer).
bool hzb_hides(vec3 c, float r) {
	vec4 v = occ.view * vec4(c, 1.0);
	float zn = -v.z - r; // (the sphere's nearest depth along the view)
	if (zn < occ.cam.w) {
		return false;
	}
	float min_depth = length(v.xyz) - r;
	// its screen rect: the centre's projection and the radius at the nearest depth, a tenth wider (off axis a
	// sphere's outline is an ellipse a little off its centre's projection)
	vec4 p = occ.proj * v;
	vec2 n = p.xy / p.w * 0.5 + 0.5;
	vec2 ext = vec2(abs(occ.proj[0][0]), abs(occ.proj[1][1])) * (r * 1.1 / zn) * 0.5;
	vec2 mn = clamp(n - ext, 0.0, 1.0);
	vec2 mx = clamp(n + ext, 0.0, 1.0);
	if (any(greaterThanEqual(mn, mx))) {
		return false; // (off screen: the frustum's business)
	}
	uvec4 m0 = occ.mips[0];
	vec2 diag = (mx - mn) * vec2(m0.yz);
	int lod = clamp(int(ceil(log2(max(max(diag.x, diag.y), 1.0)))), 0, int(params.occlusion) - 1);
	uvec4 m = occ.mips[lod];
	int w = int(m.y), h = int(m.z);
	int x0 = clamp(int(mn.x * w) - 1, 0, w - 1), x1 = clamp(int(mx.x * w) + 1, 0, w - 1);
	int y0 = clamp(int(mn.y * h) - 1, 0, h - 1), y1 = clamp(int(mx.y * h) + 1, 0, h - 1);
	if ((x1 - x0 + 1) * (y1 - y0 + 1) > 64) {
		return false;
	}
	for (int y = y0; y <= y1; y++) {
		for (int x = x0; x <= x1; x++) {
			if (hzb.data[m.x + uint(y * w + x)] > min_depth) {
				return false;
			}
		}
	}
	return true;
}

// The level drawn in view v (-1: none).
int pick(Instance inst, Archetype a, uint vi, vec3 c, float r, float s) {
	View v = views.data[vi];
	if (!in_view(v, c, r)) {
		return -1;
	}
	if (!group_allows(inst, v)) {
		return -1;
	}
	if (vi == 0u && params.occlusion > 0u) {
		// (MODE_COUNT stamps the frame it was seen; both passes then draw it while seen within the timeout)
		uint ii = params.pad0 > 0u ? params.pad1 + inst.pad % params.pad2
								   : gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 64u + gl_GlobalInvocationID.x;
#ifdef MODE_COUNT
		if (!hzb_hides(c, r)) {
			stamps.data[ii] = params.frame;
		}
#endif
		if (params.frame - stamps.data[ii] >= OCCLUSION_TIMEOUT) {
			return -1;
		}
	}
	float allow = v.lod.y / (view_scale(v, c, r) * s); // metres of error allowed
	int l = 0;
	for (uint j = 1u; j < a.level_count; j++) {
		if (levels.data[a.first_level + j].error <= allow) {
			l = int(j);
		}
	}
	return l;
}

void main() {
	uint i = gl_GlobalInvocationID.y * gl_NumWorkGroups.x * 64u + gl_GlobalInvocationID.x;
	bool from_source = params.pad0 > 0u;
	if (from_source) {
		if (i >= min(gen_counts.data[params.pad0 - 1u], params.pad2)) {
			return; // (past what the source wrote this frame)
		}
		i += params.pad1;
	} else if (i >= params.instance_count) {
		return;
	}
#ifdef MODE_WRITE
	uvec2 pk = picks.data[i];
	if (pk.x == 0u && pk.y == 0u) {
		return; // (drawn in no view: nothing more read)
	}
#else
	uvec2 pk = uvec2(0u);
	uint want = from_source ? 0xFFFFFFFFu : chunk_vis.data[i / CHUNK];
	if (want == 0u) {
		picks.data[i] = uvec2(0u);
		return; // (no view wants its chunk: its instance isn't even read)
	}
#endif
	Instance inst = instances.data[i];
	if ((inst.flags & FLAG_DISABLED) != 0u) {
#ifdef MODE_COUNT
		picks.data[i] = uvec2(0u);
#endif
		return;
	}
	Archetype a = archetypes.data[inst.archetype];
	vec3 c = vec3(dot(inst.xf[0], vec4(a.sphere.xyz, 1.0)), dot(inst.xf[1], vec4(a.sphere.xyz, 1.0)), dot(inst.xf[2], vec4(a.sphere.xyz, 1.0)));
	vec3 bx = vec3(inst.xf[0].x, inst.xf[1].x, inst.xf[2].x);
	vec3 by = vec3(inst.xf[0].y, inst.xf[1].y, inst.xf[2].y);
	vec3 bz = vec3(inst.xf[0].z, inst.xf[1].z, inst.xf[2].z);
	float s = sqrt(max(dot(bx, bx), max(dot(by, by), dot(bz, bz))));
	float r = a.sphere.w * s;

	for (uint vi = 0u; vi < params.view_count; vi++) {
		if ((params.view_mask & (1u << vi)) == 0u) {
			continue;
		}
#ifdef MODE_COUNT
		if ((want & (1u << vi)) == 0u) {
			continue;
		}
		int l = pick(inst, a, vi, c, r, s);
		if (l < 0) {
			continue;
		}
		uint bits = uint(min(l + 1, 15)) << ((vi & 7u) * 4u);
		if (vi < 8u) {
			pk.x |= bits;
		} else {
			pk.y |= bits;
		}
#else
		int l = int(((vi < 8u ? pk.x : pk.y) >> ((vi & 7u) * 4u)) & 15u) - 1;
		if (l < 0) {
			continue;
		}
#endif
		Level lv = levels.data[a.first_level + uint(l)];
		for (uint d = 0u; d < lv.draw_count; d++) {
			uint g = draws.data[lv.first_draw + d];
			Piece p = pieces.data[g];
			if ((batches.data[p.batch].view_mask & (1u << vi)) == 0u) {
				continue;
			}
			uint e = vi * params.piece_total + g;
#ifdef MODE_COUNT
			atomicAdd(counts.data[e], 1u);
#else
			uint slot = atomicAdd(counts.data[e], 1u);
			if (slot >= params.capacity) {
				atomicAdd(stats.data[1], 1u);
				continue;
			}
			vec4 r0 = inst.xf[0], r1 = inst.xf[1], r2 = inst.xf[2];
			if (lv.has_local != 0u) {
				// out = inst * local (both 3x4 row-major with an implied 0 0 0 1 row)
				mat4 A = mat4(inst.xf[0], inst.xf[1], inst.xf[2], vec4(0.0, 0.0, 0.0, 1.0)); // rows as columns: A = M^T
				mat4 B = mat4(lv.local[0], lv.local[1], lv.local[2], vec4(0.0, 0.0, 0.0, 1.0));
				mat4 P = B * A; // (M L)^T = L^T M^T
				r0 = P[0];
				r1 = P[1];
				r2 = P[2];
			}
			uint o = slot * 4u;
			outputs.data[o + 0u] = r0;
			outputs.data[o + 1u] = r1;
			outputs.data[o + 2u] = r2;
			outputs.data[o + 3u] = inst.custom;
#endif
		}
	}
#ifdef MODE_COUNT
	picks.data[i] = pk;
#endif
}

#endif

#ifdef MODE_SCAN

shared uint partial[256];

void main() {
	uint seg = gl_WorkGroupID.x; // view * batch_count + batch
	uint vi = seg / params.batch_count;
	uint b = seg % params.batch_count;
	Batch bt = batches.data[b];
	uint base = vi * params.piece_total + bt.first_piece;
	uint sum = 0u;
	for (uint k = gl_LocalInvocationID.x; k < bt.piece_count; k += 256u) {
		sum += counts.data[base + k];
	}
	partial[gl_LocalInvocationID.x] = sum;
	barrier();
	for (uint w = 128u; w > 0u; w >>= 1u) {
		if (gl_LocalInvocationID.x < w) {
			partial[gl_LocalInvocationID.x] += partial[gl_LocalInvocationID.x + w];
		}
		barrier();
	}
	if (gl_LocalInvocationID.x == 0u) {
		segments.data[seg].x = partial[0];
	}
}

#endif

#ifdef MODE_TOP

shared uint partial[256];

void main() {
	// each segment's first instance: an exclusive scan over every segment, in order
	uint n = params.view_count * params.batch_count;
	uint t = gl_LocalInvocationID.x;
	uint per = (n + 255u) / 256u;
	uint lo = t * per;
	uint hi = min(lo + per, n);
	uint sum = 0u;
	for (uint k = lo; k < hi; k++) {
		sum += segments.data[k].x;
	}
	partial[t] = sum;
	barrier();
	// (Hillis-Steele inclusive scan of the 256 partial sums)
	for (uint w = 1u; w < 256u; w <<= 1u) {
		uint add = t >= w ? partial[t - w] : 0u;
		barrier();
		partial[t] += add;
		barrier();
	}
	uint run = t > 0u ? partial[t - 1u] : 0u;
	for (uint k = lo; k < hi; k++) {
		segments.data[k].y = run;
		run += segments.data[k].x;
	}
	if (t == 255u) {
		uint total = partial[255];
		stats.data[0] = min(total, params.capacity);
	}
	if (t < params.view_count) {
		uint v_total = 0u;
		for (uint b = 0u; b < params.batch_count; b++) {
			v_total += segments.data[t * params.batch_count + b].x;
		}
		stats.data[2u + t] = v_total;
	}
}

#endif

#ifdef MODE_EMIT

shared uint s_cnt[256];
shared uint s_nz[256];
shared uint carry_cnt;
shared uint carry_nz;
shared uint tri_sum;

void main() {
	uint seg = gl_WorkGroupID.x;
	uint vi = seg / params.batch_count;
	uint b = seg % params.batch_count;
	Batch bt = batches.data[b];
	uint base = vi * params.piece_total + bt.first_piece;
	uint first = segments.data[seg].y;
	uint t = gl_LocalInvocationID.x;
	if (t == 0u) {
		carry_cnt = 0u;
		carry_nz = 0u;
		tri_sum = 0u;
	}
	barrier();
	for (uint k0 = 0u; k0 < bt.piece_count; k0 += 256u) {
		uint k = k0 + t;
		uint c = k < bt.piece_count ? counts.data[base + k] : 0u;
		s_cnt[t] = c;
		s_nz[t] = c > 0u ? 1u : 0u;
		barrier();
		for (uint w = 1u; w < 256u; w <<= 1u) {
			uint ac = t >= w ? s_cnt[t - w] : 0u;
			uint an = t >= w ? s_nz[t - w] : 0u;
			barrier();
			s_cnt[t] += ac;
			s_nz[t] += an;
			barrier();
		}
		if (k < bt.piece_count) {
			uint at = first + carry_cnt + s_cnt[t] - c; // this piece's first instance
			counts.data[base + k] = at; // (MODE_WRITE's cursor)
			if (c > 0u) {
				uint visible = at >= params.capacity ? 0u : min(c, params.capacity - at);
				uint slot = base + carry_nz + s_nz[t] - 1u;
				Piece p = pieces.data[bt.first_piece + k];
				commands.data[slot * 5u + 0u] = p.index_count;
				commands.data[slot * 5u + 1u] = visible;
				commands.data[slot * 5u + 2u] = p.first_index;
				commands.data[slot * 5u + 3u] = uint(p.vertex_offset);
				commands.data[slot * 5u + 4u] = at;
				atomicAdd(tri_sum, visible * (p.index_count / 3u));
			}
		}
		barrier();
		if (t == 255u) {
			carry_cnt += s_cnt[255];
			carry_nz += s_nz[255];
		}
		barrier();
	}
	if (t == 0u) {
		draw_counts.data[seg] = carry_nz;
		segments.data[seg].z = tri_sum;
		segments.data[seg].w = carry_nz;
	}
	// (the rest of the segment's commands drawn empty: without indirect counts every one of them is drawn)
	for (uint k = carry_nz + t; k < bt.piece_count; k += 256u) {
		commands.data[(base + k) * 5u + 1u] = 0u;
	}
}

#endif

#ifdef MODE_GEN_EMIT

// A generator's command for the camera's view (view 0): its batch's first command, as many instances as it emitted
// (fields: instance_count the counter, capacity its region's size, group_count the global piece, frame its region's
// first slot, occlusion its batch).
void main() {
	uint g = params.group_count;
	uint n = min(gen_counts.data[params.instance_count], params.capacity);
	Piece p = pieces.data[g];
	uint slot = batches.data[params.occlusion].first_piece; // (view 0's range of its batch)
	commands.data[slot * 5u + 0u] = p.index_count;
	commands.data[slot * 5u + 1u] = n;
	commands.data[slot * 5u + 2u] = p.first_index;
	commands.data[slot * 5u + 3u] = uint(p.vertex_offset);
	commands.data[slot * 5u + 4u] = params.frame;
	draw_counts.data[params.occlusion] = n > 0u ? 1u : 0u;
}

#endif

#if defined(MODE_BOUNDS) || defined(MODE_CHUNKS)

// an instance's world sphere (as MODE_COUNT works it out) and its scale
vec4 inst_sphere(Instance inst, Archetype a, out float s) {
	vec3 c = vec3(dot(inst.xf[0], vec4(a.sphere.xyz, 1.0)), dot(inst.xf[1], vec4(a.sphere.xyz, 1.0)), dot(inst.xf[2], vec4(a.sphere.xyz, 1.0)));
	vec3 bx = vec3(inst.xf[0].x, inst.xf[1].x, inst.xf[2].x);
	vec3 by = vec3(inst.xf[0].y, inst.xf[1].y, inst.xf[2].y);
	vec3 bz = vec3(inst.xf[0].z, inst.xf[1].z, inst.xf[2].z);
	s = sqrt(max(dot(bx, bx), max(dot(by, by), dot(bz, bz))));
	return vec4(c, a.sphere.w * s);
}

#endif

#ifdef MODE_BOUNDS

// A changed chunk's bounds: the mean of its live instances' centres, the radius round them all, the farthest drawn.
void main() {
	uint k = gl_GlobalInvocationID.x;
	if (k >= params.pad0) {
		return;
	}
	uint c = dirty.data[k];
	uint i0 = c * CHUNK, i1 = min(i0 + CHUNK, params.instance_count);
	vec3 sum = vec3(0.0);
	uint live = 0u;
	for (uint i = i0; i < i1; i++) {
		Instance inst = instances.data[i];
		if ((inst.flags & FLAG_DISABLED) != 0u) {
			continue;
		}
		float s;
		sum += inst_sphere(inst, archetypes.data[inst.archetype], s).xyz;
		live++;
	}
	Chunk ch;
	ch.sphere = vec4(0.0);
	ch.gone = 0.0;
	ch.live = live;
	ch.pad0 = 0u;
	ch.pad1 = 0u;
	if (live > 0u) {
		vec3 cen = sum / float(live);
		float r = 0.0, gone = 0.0;
		for (uint i = i0; i < i1; i++) {
			Instance inst = instances.data[i];
			if ((inst.flags & FLAG_DISABLED) != 0u) {
				continue;
			}
			Archetype a = archetypes.data[inst.archetype];
			float s;
			vec4 sp = inst_sphere(inst, a, s);
			r = max(r, distance(cen, sp.xyz) + sp.w);
			// (its last level draws nothing: it is gone past that error; else never)
			Level last = levels.data[a.first_level + a.level_count - 1u];
			gone = max(gone, (last.draw_count == 0u && a.level_count > 1u) ? last.error * s : 1e30);
		}
		ch.sphere = vec4(cen, r);
		ch.gone = gone;
	}
	chunks.data[c] = ch;
}

#endif

#ifdef MODE_CHUNKS

// Each chunk against every view: in its frustum, and not all gone at its nearest.
void main() {
	uint c = gl_GlobalInvocationID.x;
	uint n = (params.instance_count + CHUNK - 1u) / CHUNK;
	if (c >= n) {
		return;
	}
	Chunk ch = chunks.data[c];
	uint want = 0u;
	if (ch.live > 0u) {
		for (uint vi = 0u; vi < params.view_count; vi++) {
			if ((params.view_mask & (1u << vi)) == 0u) {
				continue;
			}
			View v = views.data[vi];
			bool in_view = true;
			uint np = uint(v.lod.z);
			for (uint k = 0u; k < np; k++) {
				if (dot(v.planes[k].xyz, ch.sphere.xyz) - v.planes[k].w > ch.sphere.w) {
					in_view = false;
					break;
				}
			}
			if (!in_view) {
				continue;
			}
			float scale = v.eye.w > 0.5 ? v.lod.x : v.lod.x / max(distance(v.eye.xyz, ch.sphere.xyz) - ch.sphere.w, 0.05);
			if (ch.gone < 1e29 && ch.gone * scale <= v.lod.y) {
				continue; // (every instance in it gone at this distance)
			}
			want |= 1u << vi;
		}
	}
	chunk_vis.data[c] = want;
}

#endif
