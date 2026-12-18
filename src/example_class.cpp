#include "example_class.h"
#include <cmath>
#include <cstdlib>
#include <vector>

using namespace godot;

struct TreeVoxelOffset { int8_t dx, dy, dz; uint8_t id; };
static std::vector<TreeVoxelOffset> tree_archetypes[100];
static std::mutex s_tree_archetype_mutex;
std::atomic<int> VoxelBody3D::built_tree_archetypes_count{0};

float cyd_fast_hash(int x, int y, int z, int seed) {
	int32_t n = (int32_t)((uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)z * 2147483647u + (uint32_t)seed * 1610612741u);
	n = (int32_t)((uint32_t)(n ^ (n >> 13)) * 1274126177u);
	return (float)((n ^ (n >> 16)) & 0x7FFFFFFF) / 2147483647.0f;
}

static float smooth_noise3(float x, float y, float z, int seed) {
	int ix = (int)std::floor(x), iy = (int)std::floor(y), iz = (int)std::floor(z);
	float fx = x - ix, fy = y - iy, fz = z - iz;
	fx = fx*fx*(3.0f-2.0f*fx); fy = fy*fy*(3.0f-2.0f*fy); fz = fz*fz*(3.0f-2.0f*fz);
	auto h = [&](int dx, int dy, int dz) { return cyd_fast_hash(ix+dx, iy+dy, iz+dz, seed); };
	float c00 = h(0,0,0)*(1-fx)+h(1,0,0)*fx, c10 = h(0,1,0)*(1-fx)+h(1,1,0)*fx;
	float c01 = h(0,0,1)*(1-fx)+h(1,0,1)*fx, c11 = h(0,1,1)*(1-fx)+h(1,1,1)*fx;
	return (c00*(1-fy)+c10*fy)*(1-fz) + (c01*(1-fy)+c11*fy)*fz;
}

int cyd_get_global_terrain_y(int gx, int gz, int seed) {
	float base_und = smooth_noise3(gx * 0.007f, 0.0f, gz * 0.007f, seed + 101) * 9.0f;
	float detail = smooth_noise3(gx * 0.022f, 0.0f, gz * 0.022f, seed + 202) * 2.5f;
	float hill_n = smooth_noise3(gx * 0.0026f, 0.0f, gz * 0.0026f, seed);
	float hill_h = 0.0f;
	if (hill_n > 0.34f) {
		float t = CLAMP((hill_n - 0.34f) / 0.66f, 0.0f, 1.0f);
		t = t * t * (3.0f - 2.0f * t);
		hill_h = t * 52.0f;
	}
	return CLAMP((int)(10.0f + base_und + detail + hill_h), 7, 74);
}

static inline int floor_div_int(int a, int b) {
	int d = a / b, r = a % b;
	return (r != 0 && ((r < 0) ^ (b < 0))) ? (d - 1) : d;
}

void VoxelBody3D::build_single_tree_archetype(int idx) {
	if (idx < 0 || idx >= 100 || !tree_archetypes[idx].empty()) return;
	const int TX = 84, TY = 102, TZ = 84;
	std::vector<uint8_t> tg(TX * TY * TZ, 0);
	auto t_idx = [&](int x, int y, int z) -> int { return x + TX * (y + TY * z); };
	auto t_set = [&](int x, int y, int z, uint8_t id) {
		if (x >= 0 && x < TX && y >= 0 && y < TY && z >= 0 && z < TZ) tg[t_idx(x, y, z)] = id;
	};
	auto t_get = [&](int x, int y, int z) -> uint8_t {
		return (x >= 0 && x < TX && y >= 0 && y < TY && z >= 0 && z < TZ) ? tg[t_idx(x, y, z)] : 0;
	};
	int seed = 1337 + idx * 9173, tgx = 42, tgz = 42, tby = 6;
	auto draw_leaf = [&](float cx, float cy, float cz, float rad) {
		int ir = (int)std::ceil(rad);
		for (int dz = -ir; dz <= ir; ++dz)
			for (int dy = -ir; dy <= ir; ++dy)
				for (int dx = -ir; dx <= ir; ++dx) {
					float d2 = (dx*dx + dy*dy*1.4f + dz*dz) / (rad*rad);
					int vx = (int)cx + dx, vy = (int)cy + dy, vz = (int)cz + dz;
					if (d2 <= 1.0f && (d2 <= 0.68f || cyd_fast_hash(vx, vy, vz, seed + 77) > ((d2 - 0.68f) * 1.45f))) {
						if (t_get(vx, vy, vz) == 0) t_set(vx, vy, vz, 35);
					}
				}
	};
	float rot_off = cyd_fast_hash(idx, 9, idx * 3, seed) * 6.2831f;
	int trunk_h = 54 + (int)(cyd_fast_hash(idx, 3, idx * 7, seed) * 20.0f);
	float base_r = 5.4f + cyd_fast_hash(idx, 5, 2, seed) * 1.2f;
	for (int h = -6; h < trunk_h; ++h) {
		float wobble = (h > 4) ? 0.6f : 0.0f;
		float cx = tgx + std::sin(h * 0.05f + rot_off) * wobble, cz = tgz + std::cos(h * 0.05f + rot_off) * wobble;
		int cy = tby + h;
		float rad = base_r - (float)MAX(0, h) / trunk_h * 2.3f + (h < 6 ? (6 - MAX(0, h)) * 0.25f : 0.0f);
		int ir = (int)std::ceil(rad);
		for (int dz = -ir; dz <= ir; ++dz)
			for (int dx = -ir; dx <= ir; ++dx) {
				float d = std::sqrt((float)(dx*dx + dz*dz));
				if (d <= rad - 1.3f) t_set((int)cx + dx, cy, (int)cz + dz, 33);
				else if (d <= rad) t_set((int)cx + dx, cy, (int)cz + dz, 34);
			}
	}
	int branch_cnt = 7 + (idx % 4);
	for (int b = 0; b < branch_cnt; ++b) {
		int start_h = (trunk_h - 24) + (b * 3), b_len = 18 + ((b + idx) % 4) * 3;
		float ang = rot_off + b * 2.39996f, dir_x = std::cos(ang), dir_z = std::sin(ang), pitch = 0.30f + ((b + idx) % 3) * 0.11f;
		float bx = (float)tgx, by = (float)(tby + start_h), bz = (float)tgz;
		for (int step = 1; step <= b_len; ++step) {
			bx += dir_x; bz += dir_z; by += pitch;
			int brad = (step < 8) ? 2 : 1;
			for (int oz = -brad; oz <= brad; ++oz)
				for (int oy = -brad; oy <= brad; ++oy)
					for (int ox = -brad; ox <= brad; ++ox)
						if (ox*ox + oy*oy + oz*oz <= brad*brad)
							t_set((int)bx + ox, (int)by + oy, (int)bz + oz, (brad == 2 && ox == 0 && oy == 0 && oz == 0) ? 33 : 34);
			if (step == 10 || step == b_len - 4) {
				for (int side = -1; side <= 1; side += 2) {
					float sang = ang + side * 0.75f, sx = bx, sy = by, sz = bz;
					for (int ss = 1; ss <= 9; ++ss) {
						sx += std::cos(sang); sz += std::sin(sang); sy += 0.25f;
						t_set((int)sx, (int)sy, (int)sz, 33); t_set((int)sx, (int)sy + 1, (int)sz, 34);
					}
					draw_leaf(sx, sy + 2.0f, sz, 6.2f);
				}
			}
		}
		draw_leaf(bx, by + 2.5f, bz, 7.8f);
		t_set((int)bx, (int)by - 2, (int)bz, 37); t_set((int)bx, (int)by - 3, (int)bz, 38);
	}
	draw_leaf((float)tgx, (float)(tby + trunk_h + 5), (float)tgz, 10.2f);
	// Levegőben lógó / leszakadt levélpöttyök (id 35) eltávolítása BFS-sel: minden levélnek kapcsolódnia kell a törzshöz/ágakhoz!
	std::vector<uint8_t> conn(TX * TY * TZ, 0);
	std::vector<int> bfs_q;
	bfs_q.reserve(16384);
	for (int z = 0; z < TZ; ++z) {
		for (int y = 0; y < TY; ++y) {
			for (int x = 0; x < TX; ++x) {
				int idx0 = t_idx(x, y, z);
				uint8_t id = tg[idx0];
				if (id == 33 || id == 34) {
					conn[idx0] = 1;
					bfs_q.push_back(idx0);
				}
			}
		}
	}
	const int dx6[6] = {1, -1, 0, 0, 0, 0};
	const int dy6[6] = {0, 0, 1, -1, 0, 0};
	const int dz6[6] = {0, 0, 0, 0, 1, -1};
	size_t head = 0;
	while (head < bfs_q.size()) {
		int cur = bfs_q[head++];
		int cx0 = cur % TX;
		int rem = cur / TX;
		int cy0 = rem % TY;
		int cz0 = rem / TY;
		for (int d = 0; d < 6; ++d) {
			int nx = cx0 + dx6[d], ny = cy0 + dy6[d], nz = cz0 + dz6[d];
			if (nx < 0 || nx >= TX || ny < 0 || ny >= TY || nz < 0 || nz >= TZ) continue;
			int nidx = t_idx(nx, ny, nz);
			if (!conn[nidx] && tg[nidx] != 0) {
				conn[nidx] = 1;
				bfs_q.push_back(nidx);
			}
		}
	}
	std::vector<TreeVoxelOffset>& out = tree_archetypes[idx]; out.reserve(5000);
	for (int z = 0; z < TZ; ++z)
		for (int y = 0; y < TY; ++y)
			for (int x = 0; x < TX; ++x) {
				int idx0 = t_idx(x, y, z);
				uint8_t id = tg[idx0];
				if (id != 0 && (conn[idx0] || id == 37 || id == 38)) {
					out.push_back({(int8_t)(x - tgx), (int8_t)(y - tby), (int8_t)(z - tgz), id});
				}
			}
}

int VoxelBody3D::build_next_tree_archetype() {
	std::lock_guard<std::mutex> lock(s_tree_archetype_mutex);
	int cur = built_tree_archetypes_count.load(std::memory_order_relaxed);
	if (cur >= 100) return 100;
	build_single_tree_archetype(cur);
	cur++;
	built_tree_archetypes_count.store(cur, std::memory_order_release);
	return cur;
}

int VoxelBody3D::ensure_tree_archetypes(int target_count) {
	int clamped_target = CLAMP(target_count, 0, 100);
	int cur = built_tree_archetypes_count.load(std::memory_order_acquire);
	if (cur >= clamped_target) return cur;
	std::lock_guard<std::mutex> lock(s_tree_archetype_mutex);
	cur = built_tree_archetypes_count.load(std::memory_order_relaxed);
	while (cur < clamped_target) {
		build_single_tree_archetype(cur);
		cur++;
		built_tree_archetypes_count.store(cur, std::memory_order_release);
	}
	return cur;
}

void VoxelBody3D::stamp_cached_tree_in_sector(int gx_min, int gz_min, int tree_gx, int tree_gz, int tree_base_y, int arch_id) {
	if (tree_gx + 42 < gx_min || tree_gx - 42 >= gx_min + size_x || tree_gz + 42 < gz_min || tree_gz - 42 >= gz_min + size_z) return;
	const std::vector<TreeVoxelOffset>& tv = tree_archetypes[arch_id];
	for (size_t i = 0; i < tv.size(); ++i) {
		const TreeVoxelOffset& v = tv[i];
		int lx = (tree_gx + v.dx) - gx_min, lz = (tree_gz + v.dz) - gz_min, ly = tree_base_y + v.dy;
		if (lx >= 0 && lx < size_x && lz >= 0 && lz < size_z && ly >= 0 && ly < size_y) {
			if (v.id == 35 && get_voxel(lx, ly, lz) != 0) continue;
			set_voxel(lx, ly, lz, v.id);
		}
	}
	if (tree_gx + 26 < gx_min || tree_gx - 26 >= gx_min + size_x || tree_gz + 26 < gz_min || tree_gz - 26 >= gz_min + size_z) return;
	float base_ang = (arch_id * 1.13f);
	for (int r = 0; r < 8; ++r) {
		float ang = base_ang + r * 0.7854f + cyd_fast_hash(r, tree_gx, tree_gz, cached_world_seed) * 0.25f;
		float dx = std::cos(ang), dz = std::sin(ang);
		int root_len = 16 + (r % 3) * 3;
		for (int step = 3; step <= root_len; ++step) {
			float curve = std::sin(step * 0.35f + r) * 1.4f;
			int rgx = (int)(tree_gx + dx * step - dz * curve), rgz = (int)(tree_gz + dz * step + dx * curve);
			int lx = rgx - gx_min, lz = rgz - gz_min;
			if (lx >= 0 && lx < size_x && lz >= 0 && lz < size_z) {
				int surf_y = cyd_get_global_terrain_y(rgx, rgz, cached_world_seed), top_expose = (step < 8) ? 2 : 1;
				for (int ry = surf_y - 1; ry <= surf_y + top_expose; ++ry) {
					set_voxel(lx, ry, lz, 36);
					if (step < 11 && lx + 1 < size_x) set_voxel(lx + 1, ry, lz, 36);
				}
			}
			if (step == 8 || step == 13) {
				float side_ang = ang + ((step == 8) ? 0.85f : -0.85f), sdx = std::cos(side_ang), sdz = std::sin(side_ang);
				for (int ss = 1; ss <= 7; ++ss) {
					int sgx = rgx + (int)(sdx * ss), sgz = rgz + (int)(sdz * ss), slx = sgx - gx_min, slz = sgz - gz_min;
					if (slx >= 0 && slx < size_x && slz >= 0 && slz < size_z) {
						int s_sy = cyd_get_global_terrain_y(sgx, sgz, cached_world_seed);
						set_voxel(slx, s_sy, slz, 36); set_voxel(slx, s_sy + 1, slz, 36);
					}
				}
			}
		}
	}
}

void VoxelBody3D::wake_up() {
	if (!is_sleeping && voxel_durability.size() == voxel_ids.size()) return;
	uint8_t* ids_w = voxel_ids.ptrw();
	if (is_terrain_chunk && !ores_generated) {
		for (int z = 0; z < size_z; ++z) {
			int gz = chunk_gz_origin + z;
			for (int x = 0; x < size_x; ++x) {
				int gx = chunk_gx_origin + x, sy = get_surface_y(x, z);
				for (int y = 1; y < sy - 4; ++y) {
					int idx = get_index(x, y, z);
					if (ids_w[idx] != 17 && ids_w[idx] != 1) continue;
					uint8_t pid = 17;
					if (y >= sy - 7) pid = 8;
					else if (smooth_noise3(gx*0.12f, y*0.12f, gz*0.12f, cached_world_seed+19) > 0.68f) {
						float ro = cyd_fast_hash(gx, y, gz, cached_world_seed + 33);
						pid = (ro < 0.03f) ? 29 : ((ro < 0.20f) ? 28 : ((ro < 0.50f) ? 25 : 24));
					}
					ids_w[idx] = pid;
				}
			}
		}
		ores_generated = true;
	}
	int total = size_x * size_y * size_z;
	voxel_durability.resize(total);
	int32_t* dur_w = voxel_durability.ptrw();
	for (int i = 0; i < total; ++i) {
		uint8_t id = ids_w[i];
		dur_w[i] = (id != 0) ? PixelDatabase::get_pixel_fast(id).max_durability : 0;
	}
	is_sleeping = false;
}

void VoxelBody3D::generate_biome1_voxels_internal(int chunk_x, int chunk_z, int world_seed) {
	if (size_y < 168 || voxel_ids.size() != size_x * size_y * size_z) {
		initialize_grid_internal(size_x, 168, size_z, voxel_scale, false);
	}
	int arch_count = ensure_tree_archetypes(24);
	voxel_ids.fill(0); max_filled_y = 0;
	min_terrain_y = 999; max_terrain_y = 0; min_mined_y = 999;
	high_min_x = size_x; high_max_x = -1; high_min_z = size_z; high_max_z = -1;
	is_terrain_chunk = true; ores_generated = false; cached_world_seed = world_seed;
	int gx_min = chunk_x * size_x, gz_min = chunk_z * size_z;
	chunk_gx_origin = gx_min; chunk_gz_origin = gz_min;
	uint8_t* ids_w = voxel_ids.ptrw();
	for (int z = 0; z < size_z; ++z) {
		int gz = gz_min + z;
		for (int x = 0; x < size_x; ++x) {
			int gx = gx_min + x, surf_y = cyd_get_global_terrain_y(gx, gz, world_seed);
			if (surf_y < min_terrain_y) min_terrain_y = surf_y;
			if (surf_y > max_terrain_y) max_terrain_y = surf_y;
			if (surf_y > max_filled_y) max_filled_y = surf_y;
			for (int y = 0; y < surf_y - 3; ++y) ids_w[get_index(x, y, z)] = 17;
			for (int y = MAX(0, surf_y - 3); y < surf_y; ++y) ids_w[get_index(x, y, z)] = 1;
			ids_w[get_index(x, surf_y, z)] = 51;
			float fl = cyd_fast_hash(gx, surf_y, gz, world_seed + 99);
			if (fl < 0.016f) {
				int gh = 1 + (int)(cyd_fast_hash(gx, 1, gz, world_seed) * 2.0f);
				for (int h = 1; h <= gh; ++h) set_voxel(x, surf_y + h, z, 52);
			} else if (fl > 0.996f) {
				set_voxel(x, surf_y + 1, z, 55); set_voxel(x, surf_y + 2, z, 54);
			}
		}
	}
	const int CELL = 84;
	int center_cx = floor_div_int(gx_min + size_x / 2, CELL), center_cz = floor_div_int(gz_min + size_z / 2, CELL);
	for (int tcz = center_cz - 1; tcz <= center_cz + 1; ++tcz) {
		for (int tcx = center_cx - 1; tcx <= center_cx + 1; ++tcx) {
			int tgx = tcx * CELL + 22 + (int)(cyd_fast_hash(tcx, 23, tcz, world_seed) * 40.0f);
			int tgz = tcz * CELL + 22 + (int)(cyd_fast_hash(tcx, 37, tcz, world_seed) * 40.0f);
			if (tcx == 0 && tcz == 0) { tgx = 42; tgz = 42; }
			int tby = cyd_get_global_terrain_y(tgx, tgz, world_seed);
			int yn = cyd_get_global_terrain_y(tgx, tgz - 10, world_seed), ys = cyd_get_global_terrain_y(tgx, tgz + 10, world_seed);
			int ye = cyd_get_global_terrain_y(tgx + 10, tgz, world_seed), yw = cyd_get_global_terrain_y(tgx - 10, tgz, world_seed);
			int slope = MAX(MAX(yn, ys), MAX(ye, yw)) - MIN(MIN(yn, ys), MIN(ye, yw));
			float meadow_n = smooth_noise3(tgx * 0.0022f, 0.0f, tgz * 0.0022f, world_seed + 777);
			float hill_style = smooth_noise3(tgx * 0.0032f, 0.0f, tgz * 0.0032f, world_seed + 999);
			float spawn_chance = 0.55f;
			if (meadow_n < 0.35f) spawn_chance = 0.0f;
			else if (tby >= 36 && slope <= 6) spawn_chance = (hill_style < 0.28f) ? 0.0f : 0.88f;
			else if (slope > 6) spawn_chance = (hill_style > 0.68f) ? 0.0f : 0.16f;
			if ((tcx == 0 && tcz == 0) || cyd_fast_hash(tcx, 11, tcz, world_seed) < spawn_chance) {
				int32_t arch_h = (int32_t)(((uint32_t)tcx * 73856093u) ^ ((uint32_t)tcz * 19349663u));
				int arch_id = ((arch_h == INT32_MIN) ? 0 : std::abs(arch_h)) % MAX(1, arch_count);
				stamp_cached_tree_in_sector(gx_min, gz_min, tgx, tgz, tby, arch_id);
			}
			if (cyd_fast_hash(tcx, 59, tcz, world_seed) < 0.38f) {
				int rgx = tcx * CELL + 10 + (int)(cyd_fast_hash(tcx, 61, tcz, world_seed) * 14.0f);
				int rgz = tcz * CELL + 60 + (int)(cyd_fast_hash(tcx, 67, tcz, world_seed) * 14.0f);
				if (rgx + 12 >= gx_min && rgx - 12 < gx_min + size_x && rgz + 12 >= gz_min && rgz - 12 < gz_min + size_z) {
					int ry_base = cyd_get_global_terrain_y(rgx, rgz, world_seed);
					uint32_t rh = ((uint32_t)tcx * 19349663u) ^ ((uint32_t)tcz * 73856093u) ^ (uint32_t)world_seed;
					int rock_type = (int)(rh % 6u);
					bool swap_xz = ((rh >> 3) & 1u) != 0u;
					for (int dz = -9; dz <= 9; ++dz) {
						for (int dy = -3; dy <= 18; ++dy) {
							for (int dx = -9; dx <= 9; ++dx) {
								int lx = swap_xz ? dz : dx;
								int lz = swap_xz ? dx : dz;
								float n = (cyd_fast_hash(rgx + dx, ry_base + dy, rgz + dz, world_seed + 131) - 0.5f) * 0.34f;
								bool solid = false;
								if (rock_type == 0) {
									// 0: Hegyes, rétegzett sziklatorony (Sharp 1.8m Jagged Needle Spire)
									if (dy <= 17) {
										float taper = MAX(0.11f, 1.0f - (float)MAX(0, dy) / 18.0f);
										float tilt_x = (dy > 0) ? (dy * 0.14f) : 0.0f;
										float rx = 5.8f * taper, rz = 4.6f * taper;
										float d = ((lx - tilt_x) * (lx - tilt_x)) / (rx * rx) + (lz * lz) / (rz * rz);
										solid = (d + n <= 1.0f);
									}
								} else if (rock_type == 1) {
									// 1: Lyukas szikla / kőkapu (Natural Rock Arch with real see-through hole)
									if (dy <= 10) {
										float outer = (lx * lx) / 68.0f + (dy * dy) / 76.0f + (lz * lz) / 26.0f;
										bool in_hole = (std::abs(lx) <= 2 && dy >= 1 && dy <= 5 && std::abs(lz) <= 5);
										solid = (outer + n * 0.55f <= 1.0f) && !in_hole;
									}
								} else if (rock_type == 2) {
									// 2: Ferde éles pengeszikla / kristálytömb (Slanted Razor Ridge & Side Spike)
									if (dy <= 15) {
										float main_peak = ((lx - dy * 0.25f) * (lx - dy * 0.25f)) / MAX(2.0f, 30.0f - dy * 1.6f) + (lz * lz) / MAX(1.8f, 18.0f - dy * 0.9f);
										float side_peak = ((lx + 3.0f) * (lx + 3.0f)) / MAX(1.6f, 14.0f - dy * 1.3f) + ((lz - 2.0f) * (lz - 2.0f)) / MAX(1.6f, 12.0f - dy * 1.1f);
										solid = (main_peak + n <= 1.0f) || (dy <= 9 && side_peak + n <= 1.0f);
									}
								} else if (rock_type == 3) {
									// 3: Kettéhasadt hegyes ikercsúcs (Twin-Peak Sharp Split Spire)
									if (dy <= 14) {
										float t1 = MAX(0.16f, 1.0f - (float)MAX(0, dy) / 14.5f);
										float t2 = MAX(0.16f, 1.0f - (float)MAX(0, dy) / 11.5f);
										float d1 = ((lx + 3.2f) * (lx + 3.2f)) / (16.0f * t1) + (lz * lz) / (18.0f * t1);
										float d2 = ((lx - 3.2f) * (lx - 3.2f)) / (14.0f * t2) + (lz * lz) / (15.0f * t2);
										bool cleft = (std::abs(lx) <= 1 && dy >= 2);
										solid = ((d1 + n <= 1.0f) || (dy <= 11 && d2 + n <= 1.0f)) && !cleft;
									}
								} else if (rock_type == 4) {
									// 4: Áthajló, lépcsős sziklaperem (Terraced Cliff Overhang)
									if (dy <= 10) {
										float shift_x = (dy >= 4) ? 2.6f : 0.0f;
										float rx = (dy >= 6) ? 6.8f : ((dy >= 3) ? 5.0f : 5.8f);
										float d = ((lx - shift_x) * (lx - shift_x)) / (rx * rx) + (lz * lz) / 22.0f;
										solid = (d + n * 0.65f <= 1.0f);
									}
								} else {
									// 5: Átlyukasztott, csipkézett üreges szikla (Perforated Jagged Crag)
									if (dy <= 12) {
										float outer = (lx * lx) / 48.0f + (dy * dy) / 72.0f + (lz * lz) / 38.0f;
										int hx = lx - 1, hy = dy - 3;
										bool hole = (hx * hx + hy * hy <= 4);
										solid = (outer + n * 0.65f <= 1.0f) && !hole;
									}
								}
								if (solid) {
									int band = (dy + (int)std::floor(n * 4.0f)) % 5;
									uint8_t rpid = (dy >= 10) ? 21 : ((band == 0 || dy <= 1) ? 19 : ((band == 2) ? 20 : ((dy >= 4 && n > 0.08f) ? 56 : 17)));
									set_voxel(rgx + dx - gx_min, ry_base + dy, rgz + dz - gz_min, rpid);
								}
							}
						}
					}
				}
			}
		}
	}
}

void VoxelBody3D::generate_biome1_sector(int chunk_x, int chunk_z, int world_seed) {
	generate_biome1_voxels_internal(chunk_x, chunk_z, world_seed);
	rebuild_mesh();
	sleep_sector();
}

void VoxelBody3D::generate_biome1_sector_async(int chunk_x, int chunk_z, int world_seed) {
	async_generation_ready.store(false, std::memory_order_release);
	async_generation_busy.store(true, std::memory_order_release);
	generate_biome1_voxels_internal(chunk_x, chunk_z, world_seed);
	build_mesh_arrays();
	voxel_durability.resize(0);
	voxel_heat.resize(0);
	is_sleeping = true;
	async_generation_ready.store(true, std::memory_order_release);
	async_generation_busy.store(false, std::memory_order_release);
}

static inline float cyd_value_noise_2d(float x, float z, int seed) {
	int ix = (int)std::floor(x), iz = (int)std::floor(z);
	float fx = x - ix, fz = z - iz;
	fx = fx * fx * (3.0f - 2.0f * fx);
	fz = fz * fz * (3.0f - 2.0f * fz);
	float h00 = cyd_fast_hash(ix, 0, iz, seed);
	float h10 = cyd_fast_hash(ix + 1, 0, iz, seed);
	float h01 = cyd_fast_hash(ix, 0, iz + 1, seed);
	float h11 = cyd_fast_hash(ix + 1, 0, iz + 1, seed);
	float nx0 = h00 + (h10 - h00) * fx;
	float nx1 = h01 + (h11 - h01) * fx;
	return nx0 + (nx1 - nx0) * fz;
}

static inline float cyd_biome1_height_world(float wx, float wz, float vs, int seed, float& out_canopy, float& out_slope_factor) {
	float inv_s = (vs > 0.001f) ? (1.0f / vs) : 10.0f;
	float gx = wx * inv_s;
	float gz = wz * inv_s;
	float base_und = cyd_value_noise_2d(gx * 0.007f, gz * 0.007f, seed + 101) * 9.0f;
	float detail = cyd_value_noise_2d(gx * 0.022f, gz * 0.022f, seed + 202) * 2.5f;
	float hill_n = cyd_value_noise_2d(gx * 0.0026f, gz * 0.0026f, seed);
	float hill_h = 0.0f;
	if (hill_n > 0.34f) {
		float t = CLAMP((hill_n - 0.34f) / 0.66f, 0.0f, 1.0f);
		t = t * t * (3.0f - 2.0f * t);
		hill_h = t * 52.0f;
	}
	float terrain_vox = CLAMP(10.0f + base_und + detail + hill_h, 7.0f, 74.0f);
	float meadow_n = cyd_value_noise_2d(gx * 0.0022f, gz * 0.0022f, seed + 777);
	float forest_d = cyd_value_noise_2d(wx * 0.045f, wz * 0.045f, seed + 515);
	float canopy = 0.0f;
	if (meadow_n >= 0.35f && forest_d > 0.42f) {
		float f_t = CLAMP((forest_d - 0.42f) / 0.58f, 0.0f, 1.0f);
		float clump = cyd_value_noise_2d(wx * 0.14f, wz * 0.14f, seed + 616);
		if (clump > 0.36f) {
			canopy = (2.6f + 3.8f * clump) * f_t;
		}
	}
	out_canopy = canopy;
	out_slope_factor = hill_h / 52.0f;
	return (terrain_vox + 1.0f) * vs + canopy;
}

static void build_distant_horizon_arrays_internal(
		float center_wx, float center_wz, float inner_radius, float voxel_scale, int world_seed,
		PackedVector3Array& out_v, PackedVector3Array& out_n, PackedColorArray& out_c) {
	const float vs = (voxel_scale > 0.001f) ? voxel_scale : 0.1f;
	std::vector<Vector3> verts;
	std::vector<Vector3> norms;
	std::vector<Color> cols;
	verts.reserve(180000);
	norms.reserve(180000);
	cols.reserve(180000);

	auto push_tri = [&](const Vector3& a, const Vector3& b, const Vector3& c, const Vector3& n, const Color& ca, const Color& cb, const Color& cc) {
		verts.push_back(a); verts.push_back(b); verts.push_back(c);
		norms.push_back(n); norms.push_back(n); norms.push_back(n);
		cols.push_back(ca); cols.push_back(cb); cols.push_back(cc);
	};

	auto sample_horizon_pt = [&](float wx, float wz, float r_dist, float y_bias, Color& out_col) -> float {
		float canopy = 0.0f, slope_f = 0.0f;
		float h = cyd_biome1_height_world(wx, wz, vs, world_seed, canopy, slope_f);
		// Blend distant mountain silhouettes smoothly beyond 360m so 2.2 km skyline has depth
		if (r_dist > 360.0f) {
			float far_w = CLAMP((r_dist - 360.0f) / 380.0f, 0.0f, 1.0f);
			float macro_r = cyd_value_noise_2d(wx * 0.0018f, wz * 0.0018f, world_seed + 881);
			if (macro_r > 0.42f) {
				float rt = (macro_r - 0.42f) / 0.58f;
				h += rt * rt * 28.0f * far_w;
				slope_f = CLAMP(slope_f + rt * far_w * 0.65f, 0.0f, 1.0f);
			}
		}
		const PixelProperties& p_grass = PixelDatabase::get_pixel_fast(51);
		const PixelProperties& p_leaf = PixelDatabase::get_pixel_fast(35);
		const PixelProperties& p_stone = PixelDatabase::get_pixel_fast(17);
		float shade = 0.88f + 0.12f * cyd_value_noise_2d(wx * 0.06f, wz * 0.06f, world_seed + 313);
		Color base(p_grass.r, p_grass.g, p_grass.b, 1.0f);
		if (canopy > 0.8f) {
			float lt = CLAMP(canopy / 4.5f, 0.0f, 1.0f);
			Color leaf(p_leaf.r * 0.92f, p_leaf.g * 0.96f, p_leaf.b * 0.92f, 1.0f);
			base = base.lerp(leaf, lt);
		} else if (slope_f > 0.68f) {
			float st = CLAMP((slope_f - 0.68f) / 0.32f, 0.0f, 0.78f);
			Color stone(p_stone.r, p_stone.g, p_stone.b, 1.0f);
			base = base.lerp(stone, st);
		}
		out_col = Color(base.r * shade, base.g * shade, base.b * shade, 1.0f);
		return h + y_bias;
	};

	auto append_annular_ring = [&](float r_min, float r_max, float step, float y_bias, float skirt_drop) {
		float snap_cx = std::floor(center_wx / step) * step;
		float snap_cz = std::floor(center_wz / step) * step;
		int half_cells = (int)std::ceil(r_max / step) + 1;
		int grid_w = half_cells * 2 + 1;
		std::vector<float> h_grid((size_t)grid_w * (size_t)grid_w, 0.0f);
		std::vector<Color> c_grid((size_t)grid_w * (size_t)grid_w);
		std::vector<uint8_t> in_grid((size_t)grid_w * (size_t)grid_w, 0);

		float r_min_pad = MAX(0.0f, r_min - step * 1.45f);
		float r_max_pad = r_max + step * 1.45f;
		float r_min_pad_sq = r_min_pad * r_min_pad;
		float r_max_pad_sq = r_max_pad * r_max_pad;

		for (int iz = -half_cells; iz <= half_cells; ++iz) {
			float wz = snap_cz + iz * step;
			float dz = wz - center_wz;
			float dz2 = dz * dz;
			for (int ix = -half_cells; ix <= half_cells; ++ix) {
				float wx = snap_cx + ix * step;
				float dx = wx - center_wx;
				float d2 = dx * dx + dz2;
				if (d2 < r_min_pad_sq || d2 > r_max_pad_sq) continue;
				size_t gi = (size_t)(iz + half_cells) * (size_t)grid_w + (size_t)(ix + half_cells);
				float r_dist = std::sqrt(d2);
				h_grid[gi] = sample_horizon_pt(wx, wz, r_dist, y_bias, c_grid[gi]);
				in_grid[gi] = 1;
			}
		}

		float r_min_sq = r_min * r_min;
		float r_max_sq = r_max * r_max;
		const Color skirt_col(0.24f, 0.28f, 0.22f, 1.0f);
		for (int iz = -half_cells; iz < half_cells; ++iz) {
			float z0 = snap_cz + iz * step, z1 = z0 + step;
			float czm = (z0 + z1) * 0.5f - center_wz;
			for (int ix = -half_cells; ix < half_cells; ++ix) {
				float x0 = snap_cx + ix * step, x1 = x0 + step;
				float cxm = (x0 + x1) * 0.5f - center_wx;
				float d2 = cxm * cxm + czm * czm;
				if (d2 < r_min_sq || d2 > r_max_sq) continue;

				size_t i00 = (size_t)(iz + half_cells) * (size_t)grid_w + (size_t)(ix + half_cells);
				size_t i10 = i00 + 1;
				size_t i01 = i00 + (size_t)grid_w;
				size_t i11 = i01 + 1;
				if (!in_grid[i00] || !in_grid[i10] || !in_grid[i01] || !in_grid[i11]) continue;

				Vector3 p00(x0, h_grid[i00], z0);
				Vector3 p10(x1, h_grid[i10], z0);
				Vector3 p01(x0, h_grid[i01], z1);
				Vector3 p11(x1, h_grid[i11], z1);

				Vector3 n0 = (p01 - p00).cross(p10 - p00);
				if (n0.y < 0.0f) n0 = -n0;
				if (n0.length_squared() < 1e-6f) n0 = Vector3(0, 1, 0);
				else n0 = n0.normalized();

				Vector3 n1 = (p01 - p11).cross(p10 - p11);
				if (n1.y < 0.0f) n1 = -n1;
				if (n1.length_squared() < 1e-6f) n1 = Vector3(0, 1, 0);
				else n1 = n1.normalized();

				push_tri(p00, p10, p01, n0, c_grid[i00], c_grid[i10], c_grid[i01]);
				push_tri(p10, p11, p01, n1, c_grid[i10], c_grid[i11], c_grid[i01]);

				// Vertical skirt along inner/outer ring rims to guarantee zero cracks
				bool near_inner = (d2 < (r_min + step * 1.25f) * (r_min + step * 1.25f));
				bool near_outer = (d2 > (r_max - step * 1.25f) * (r_max - step * 1.25f));
				if (near_inner || near_outer) {
					Vector3 d00 = p00 - Vector3(0, skirt_drop, 0);
					Vector3 d10 = p10 - Vector3(0, skirt_drop, 0);
					Vector3 d01 = p01 - Vector3(0, skirt_drop, 0);
					Vector3 d11 = p11 - Vector3(0, skirt_drop, 0);
					Vector3 sn = near_outer ? Vector3(cxm, 0, czm).normalized() : -Vector3(cxm, 0, czm).normalized();
					push_tri(p00, d00, p10, sn, c_grid[i00], skirt_col, c_grid[i10]);
					push_tri(p10, d00, d10, sn, c_grid[i10], skirt_col, skirt_col);
					push_tri(p01, p11, d01, sn, c_grid[i01], c_grid[i11], skirt_col);
					push_tri(p11, d11, d01, sn, c_grid[i11], skirt_col, skirt_col);
				}
			}
		}
	};

	// Ring 2 (Mid-LOD): 7.2m grid cells out to 420m with -0.22m transition bias so zero z-fighting with Ring 1
	float r2_min = MAX(inner_radius - 8.0f, 68.0f);
	append_annular_ring(r2_min, 420.0f, 7.2f, -0.22f, 4.5f);

	// Ring 3 (Far-Horizon Macro-LOD): 36.0m grid cells from 408m to 2200m in the same single draw call
	append_annular_ring(408.0f, 2200.0f, 36.0f, -0.45f, 9.0f);

	const int64_t vc = (int64_t)verts.size();
	out_v.resize(vc);
	out_n.resize(vc);
	out_c.resize(vc);
	if (vc > 0) {
		Vector3* pv = out_v.ptrw();
		Vector3* pn = out_n.ptrw();
		Color* pc = out_c.ptrw();
		for (int64_t i = 0; i < vc; ++i) {
			pv[i] = verts[(size_t)i];
			pn[i] = norms[(size_t)i];
			pc[i] = cols[(size_t)i];
		}
	}
}

void VoxelBody3D::generate_distant_horizon_mesh_async(float center_wx, float center_wz, float inner_radius) {
	async_generation_ready.store(false, std::memory_order_release);
	async_generation_busy.store(true, std::memory_order_release);
	pending_indices.resize(0);
	build_distant_horizon_arrays_internal(
		center_wx, center_wz, inner_radius, voxel_scale, cached_world_seed,
		pending_vertices, pending_normals, pending_colors
	);
	is_sleeping = true;
	async_generation_ready.store(true, std::memory_order_release);
	async_generation_busy.store(false, std::memory_order_release);
}

void VoxelBody3D::generate_distant_horizon_mesh(float center_wx, float center_wz, float inner_radius) {
	generate_distant_horizon_mesh_async(center_wx, center_wz, inner_radius);
	commit_mesh_arrays();
}

