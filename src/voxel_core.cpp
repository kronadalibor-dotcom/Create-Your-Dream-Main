#include "example_class.h"
#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/base_material3d.hpp>
#include <godot_cpp/variant/vector4.hpp>
#include <cmath>
#include <algorithm>
#include <queue>
#include <vector>

using namespace godot;

extern float cyd_fast_hash(int x, int y, int z, int seed);
extern int cyd_get_global_terrain_y(int gx, int gz, int seed);

static thread_local const VoxelBody3D* s_last_damaged_body = nullptr;
static thread_local std::vector<int> s_last_destroyed;
static thread_local std::vector<int> s_bfs_stamp;
static thread_local std::vector<int> s_bfs_anchored_stamp;
static thread_local int s_bfs_cur_id = 1;

static inline Vector3 cyd_b_mul(const Basis& b, const Vector3& v) {
	return Vector3(
		b.rows[0].x * v.x + b.rows[0].y * v.y + b.rows[0].z * v.z,
		b.rows[1].x * v.x + b.rows[1].y * v.y + b.rows[1].z * v.z,
		b.rows[2].x * v.x + b.rows[2].y * v.y + b.rows[2].z * v.z
	);
}
static inline Vector3 cyd_b_inv(const Basis& b, const Vector3& v) {
	return Vector3(
		b.rows[0].x * v.x + b.rows[1].x * v.y + b.rows[2].x * v.z,
		b.rows[0].y * v.x + b.rows[1].y * v.y + b.rows[2].y * v.z,
		b.rows[0].z * v.x + b.rows[1].z * v.y + b.rows[2].z * v.z
	);
}
static inline float cyd_get_mat_mass_kg(uint8_t pid) {
	if (pid == 35 || pid == 52 || pid == 54 || pid == 55) return 0.015f;
	if (pid == 1 || pid == 51 || pid == 7 || pid == 37 || pid == 38) return 0.040f;
	if (pid == 34 || pid == 36) return 0.240f;
	if (pid == 33) return 0.340f;
	if (pid == 8 || pid == 17 || (pid >= 19 && pid <= 21) || pid == 56) return 1.450f;
	if (pid >= 24 && pid <= 31) return 2.850f;
	return 0.150f;
}
static inline bool cyd_is_bedrock_or_core(uint8_t pid) {
	return (pid == 17 || pid == 8 || pid == 56 || pid == 33 || (pid >= 24 && pid <= 31));
}

VoxelBody3D::VoxelBody3D() : async_generation_busy(false), async_generation_ready(false) {
	PixelDatabase::init_database();
	size_x = 64; size_y = 168; size_z = 64; max_filled_y = 0; voxel_scale = 0.1f;
	min_terrain_y = 0; max_terrain_y = 32; min_mined_y = 999;
	high_min_x = 0; high_max_x = -1; high_min_z = 0; high_max_z = -1;
	chunk_gx_origin = 0; chunk_gz_origin = 0; cached_world_seed = 0;
	is_terrain_chunk = false; is_sleeping = true; ores_generated = false;
	is_static_body = true; total_mass_pm = 0; center_of_mass = Vector3(0, 0, 0);
	kint_stored_damage = 0.0f; kint_timer = 0.0f;
	set_process(false); set_physics_process(false);
}
VoxelBody3D::~VoxelBody3D() {}

void VoxelBody3D::ensure_render_resources() {
	if (voxel_mesh.is_null()) { voxel_mesh.instantiate(); set_mesh(voxel_mesh); }
	if (get_material_override().is_null()) {
		if (voxel_material.is_null()) {
			voxel_material.instantiate();
			voxel_material->set_flag(BaseMaterial3D::FLAG_ALBEDO_FROM_VERTEX_COLOR, true);
			voxel_material->set_roughness(0.82f);
		}
		set_material_override(voxel_material);
	}
}

void VoxelBody3D::initialize_grid_internal(int p_x, int p_y, int p_z, float p_voxel_scale, bool touch_node_flags) {
	size_x = CLAMP(p_x, 1, 256); size_y = CLAMP(p_y, 1, 256); size_z = CLAMP(p_z, 1, 256);
	max_filled_y = 0; min_terrain_y = 0; max_terrain_y = size_y - 1; min_mined_y = 999;
	high_min_x = 0; high_max_x = size_x - 1; high_min_z = 0; high_max_z = size_z - 1;
	voxel_scale = p_voxel_scale;
	int total = size_x * size_y * size_z;
	voxel_ids.resize(total); voxel_ids.fill(0);
	voxel_durability.resize(0); voxel_heat.resize(0);
	is_sleeping = true; ores_generated = false;
	if (touch_node_flags) {
		set_process(false);
		set_physics_process(false);
	}
}

void VoxelBody3D::initialize_grid(int p_x, int p_y, int p_z, float p_voxel_scale) {
	initialize_grid_internal(p_x, p_y, p_z, p_voxel_scale, true);
}

void VoxelBody3D::sleep_sector() {
	voxel_durability.resize(0); voxel_heat.resize(0);
	is_sleeping = true; set_process(false); set_physics_process(false);
}

void VoxelBody3D::fill_block(int p_pixel_id) {
	uint8_t id = (uint8_t)CLAMP(p_pixel_id, 0, 130);
	voxel_ids.fill(id);
	if (!is_sleeping && voxel_durability.size() == voxel_ids.size()) voxel_durability.fill(PixelDatabase::get_pixel_fast(id).max_durability);
	max_filled_y = (id != 0) ? (size_y - 1) : 0;
	rebuild_mesh();
}

void VoxelBody3D::fill_box(Vector3i p_min, Vector3i p_max, int p_pixel_id) {
	uint8_t id = (uint8_t)CLAMP(p_pixel_id, 0, 130);
	uint8_t* ids_w = voxel_ids.ptrw();
	int x0 = CLAMP(p_min.x, 0, size_x - 1), x1 = CLAMP(p_max.x, 0, size_x - 1);
	int y0 = CLAMP(p_min.y, 0, size_y - 1), y1 = CLAMP(p_max.y, 0, size_y - 1);
	int z0 = CLAMP(p_min.z, 0, size_z - 1), z1 = CLAMP(p_max.z, 0, size_z - 1);
	if (id != 0 && y1 > max_filled_y) max_filled_y = y1;
	bool has_dur = (!is_sleeping && voxel_durability.size() == voxel_ids.size());
	int32_t max_dur = PixelDatabase::get_pixel_fast(id).max_durability;
	int32_t* dur_w = has_dur ? voxel_durability.ptrw() : nullptr;
	for (int z = z0; z <= z1; ++z)
		for (int y = y0; y <= y1; ++y)
			for (int x = x0; x <= x1; ++x) {
				int idx = get_index(x, y, z); ids_w[idx] = id;
				if (has_dur) dur_w[idx] = max_dur;
			}
	rebuild_mesh();
}

void VoxelBody3D::set_voxel(int x, int y, int z, int p_pixel_id) {
	if (!is_valid_coord(x, y, z)) return;
	uint8_t id = (uint8_t)CLAMP(p_pixel_id, 0, 130);
	int idx = get_index(x, y, z);
	voxel_ids.ptrw()[idx] = id;
	if (!is_sleeping && voxel_durability.size() == voxel_ids.size()) voxel_durability.ptrw()[idx] = PixelDatabase::get_pixel_fast(id).max_durability;
	if (id != 0) {
		if (y > max_filled_y) max_filled_y = y;
		if (is_terrain_chunk && y > max_terrain_y + 2) {
			if (x < high_min_x) high_min_x = x;
			if (x > high_max_x) high_max_x = x;
			if (z < high_min_z) high_min_z = z;
			if (z > high_max_z) high_max_z = z;
		}
	} else if (is_terrain_chunk && y < min_mined_y) min_mined_y = y;
}

int VoxelBody3D::get_voxel(int x, int y, int z) const { return is_valid_coord(x, y, z) ? voxel_ids.ptr()[get_index(x, y, z)] : 0; }
int VoxelBody3D::get_voxel_durability(int x, int y, int z) const {
	if (!is_valid_coord(x, y, z)) return 0;
	int idx = get_index(x, y, z);
	if (!is_sleeping && voxel_durability.size() == voxel_ids.size()) return voxel_durability.ptr()[idx];
	uint8_t id = voxel_ids.ptr()[idx];
	return (id != 0) ? PixelDatabase::get_pixel_fast(id).max_durability : 0;
}
PackedByteArray VoxelBody3D::get_voxel_ids_buffer() const { return voxel_ids; }

int VoxelBody3D::get_surface_y(int x, int z) const {
	if (x < 0 || x >= size_x || z < 0 || z >= size_z) return 14;
	const uint8_t* ids_r = voxel_ids.ptr();
	for (int y = MIN(size_y - 1, max_filled_y); y >= 0; --y) {
		uint8_t id = ids_r[get_index(x, y, z)];
		if (id == 51 || id == 1 || id == 7 || id == 8 || id == 17 || id == 56 || id == 36) return y;
	}
	return 14;
}

bool VoxelBody3D::check_cylinder_collision(Vector3 world_feet_pos, float radius, float height) const {
	if (voxel_scale <= 0.0f || voxel_ids.is_empty() || radius <= 0.0f || height <= 0.0f) return false;
	const Vector3 gp = get_world_origin_safe();
	const float inv_s = 1.0f / voxel_scale;
	const Vector3 local_pos = (world_feet_pos - gp) * inv_s;
	const float r_vox = radius * inv_s;
	const float top_ly = local_pos.y + height * inv_s;
	if (top_ly <= 0.0f) return false;
	const int min_x = MAX(0, (int)std::floor(local_pos.x - r_vox));
	const int max_x = MIN(size_x - 1, (int)std::floor(local_pos.x + r_vox));
	const int min_z = MAX(0, (int)std::floor(local_pos.z - r_vox));
	const int max_z = MIN(size_z - 1, (int)std::floor(local_pos.z + r_vox));
	const int min_y = MAX(0, (int)std::floor(local_pos.y + 1e-4f));
	const int max_y = MIN(MIN(size_y - 1, max_filled_y), (int)std::floor(top_ly - 1e-4f));
	if (min_x > max_x || min_y > max_y || min_z > max_z) return false;
	const float r_vox_sq = r_vox * r_vox;
	const uint8_t* ids_r = voxel_ids.ptr();
	for (int z = min_z; z <= max_z; ++z) {
		const float cz = CLAMP(local_pos.z, (float)z, (float)(z + 1));
		const float dz = local_pos.z - cz;
		const float dz2 = dz * dz;
		if (dz2 >= r_vox_sq) continue;
		for (int x = min_x; x <= max_x; ++x) {
			const float cx = CLAMP(local_pos.x, (float)x, (float)(x + 1));
			const float dx = local_pos.x - cx;
			if (dx * dx + dz2 >= r_vox_sq) continue;
			for (int y = min_y; y <= max_y; ++y) {
				if (is_solid_voxel_fast(ids_r, x, y, z)) return true;
			}
		}
	}
	return false;
}

float VoxelBody3D::get_ground_y_near(float world_x, float current_feet_y, float world_z) const {
	Vector3 gp = get_world_origin_safe();
	int lx = CLAMP((int)std::floor((world_x - gp.x) / voxel_scale), 0, size_x - 1);
	int lz = CLAMP((int)std::floor((world_z - gp.z) / voxel_scale), 0, size_z - 1);
	int start_vy = CLAMP((int)std::floor((current_feet_y + 0.35f - gp.y) / voxel_scale), 0, MIN(size_y - 1, max_filled_y));
	const uint8_t* ids_r = voxel_ids.ptr();
	for (int y = start_vy; y >= 0; --y) {
		uint8_t pid = ids_r[get_index(lx, y, lz)];
		if (pid != 0 && pid != 35 && pid != 52 && pid != 54 && pid != 55) {
			if (y + 1 < size_y) {
				uint8_t up = ids_r[get_index(lx, y + 1, lz)];
				if (up != 0 && up != 35 && up != 52 && up != 54 && up != 55) continue;
			}
			return (float)(y + 1) * voxel_scale;
		}
	}
	return (float)(get_surface_y(lx, lz) + 1) * voxel_scale;
}

bool VoxelBody3D::check_obb_collision_v3(Vector3 box_center, Basis box_basis, Vector3 half_ext, float min_world_y, float skin) const {
	Vector3 gp = get_world_origin_safe(), he = half_ext + Vector3(skin, skin, skin);
	float wx = std::fabs(box_basis.rows[0].x)*he.x + std::fabs(box_basis.rows[0].y)*he.y + std::fabs(box_basis.rows[0].z)*he.z;
	float wy = std::fabs(box_basis.rows[1].x)*he.x + std::fabs(box_basis.rows[1].y)*he.y + std::fabs(box_basis.rows[1].z)*he.z;
	float wz = std::fabs(box_basis.rows[2].x)*he.x + std::fabs(box_basis.rows[2].y)*he.y + std::fabs(box_basis.rows[2].z)*he.z;
	int min_lx = MAX(0, (int)std::floor((box_center.x - wx - gp.x) / voxel_scale)), max_lx = MIN(size_x - 1, (int)std::floor((box_center.x + wx - gp.x) / voxel_scale));
	int min_lz = MAX(0, (int)std::floor((box_center.z - wz - gp.z) / voxel_scale)), max_lz = MIN(size_z - 1, (int)std::floor((box_center.z + wz - gp.z) / voxel_scale));
	int min_ly = MAX(0, (int)std::floor((MAX(min_world_y, box_center.y - wy) - gp.y) / voxel_scale));
	int max_ly = MIN(MIN(size_y - 1, max_filled_y), (int)std::floor((box_center.y + wy - gp.y) / voxel_scale));
	if (min_lx > max_lx || min_ly > max_ly || min_lz > max_lz) return false;
	float hv = voxel_scale * 0.5f;
	float lim_x = he.x + (std::fabs(box_basis.rows[0].x) + std::fabs(box_basis.rows[1].x) + std::fabs(box_basis.rows[2].x)) * hv;
	float lim_y = he.y + (std::fabs(box_basis.rows[0].y) + std::fabs(box_basis.rows[1].y) + std::fabs(box_basis.rows[2].y)) * hv;
	float lim_z = he.z + (std::fabs(box_basis.rows[0].z) + std::fabs(box_basis.rows[1].z) + std::fabs(box_basis.rows[2].z)) * hv;
	const uint8_t* ids_r = voxel_ids.ptr();
	for (int lz = min_lz; lz <= max_lz; ++lz) {
		float vcz = gp.z + (lz + 0.5f) * voxel_scale;
		for (int lx = min_lx; lx <= max_lx; ++lx) {
			float vcx = gp.x + (lx + 0.5f) * voxel_scale;
			for (int ly = min_ly; ly <= max_ly; ++ly) {
				if (gp.y + (ly + 1) * voxel_scale <= min_world_y || !is_solid_voxel_fast(ids_r, lx, ly, lz)) continue;
				Vector3 rel(vcx - box_center.x, gp.y + (ly + 0.5f) * voxel_scale - box_center.y, vcz - box_center.z);
				if (std::fabs(rel.x) >= wx + hv || std::fabs(rel.y) >= wy + hv || std::fabs(rel.z) >= wz + hv) continue;
				Vector3 loc = cyd_b_inv(box_basis, rel);
				if (std::fabs(loc.x) < lim_x && std::fabs(loc.y) < lim_y && std::fabs(loc.z) < lim_z) return true;
			}
		}
	}
	return false;
}

Vector3 VoxelBody3D::compute_obb_pushout_v3(Vector3 box_center, Basis box_basis, Vector3 half_ext, float min_world_y, float skin, bool horizontal_only) const {
	Vector3 gp = get_world_origin_safe(), he = half_ext + Vector3(skin, skin, skin);
	float wx = std::fabs(box_basis.rows[0].x)*he.x + std::fabs(box_basis.rows[0].y)*he.y + std::fabs(box_basis.rows[0].z)*he.z;
	float wy = std::fabs(box_basis.rows[1].x)*he.x + std::fabs(box_basis.rows[1].y)*he.y + std::fabs(box_basis.rows[1].z)*he.z;
	float wz = std::fabs(box_basis.rows[2].x)*he.x + std::fabs(box_basis.rows[2].y)*he.y + std::fabs(box_basis.rows[2].z)*he.z;
	int min_lx = MAX(0, (int)std::floor((box_center.x - wx - gp.x) / voxel_scale)), max_lx = MIN(size_x - 1, (int)std::floor((box_center.x + wx - gp.x) / voxel_scale));
	int min_lz = MAX(0, (int)std::floor((box_center.z - wz - gp.z) / voxel_scale)), max_lz = MIN(size_z - 1, (int)std::floor((box_center.z + wz - gp.z) / voxel_scale));
	int min_ly = MAX(0, (int)std::floor((MAX(min_world_y, box_center.y - wy) - gp.y) / voxel_scale));
	int max_ly = MIN(MIN(size_y - 1, max_filled_y), (int)std::floor((box_center.y + wy - gp.y) / voxel_scale));
	if (min_lx > max_lx || min_ly > max_ly || min_lz > max_lz) return Vector3(0, 0, 0);
	float hv = voxel_scale * 0.5f;
	float lim_x = he.x + (std::fabs(box_basis.rows[0].x) + std::fabs(box_basis.rows[1].x) + std::fabs(box_basis.rows[2].x)) * hv;
	float lim_y = he.y + (std::fabs(box_basis.rows[0].y) + std::fabs(box_basis.rows[1].y) + std::fabs(box_basis.rows[2].y)) * hv;
	float lim_z = he.z + (std::fabs(box_basis.rows[0].z) + std::fabs(box_basis.rows[1].z) + std::fabs(box_basis.rows[2].z)) * hv;
	const uint8_t* ids_r = voxel_ids.ptr();
	Vector3 cur_c = box_center;
	if (!horizontal_only) {
		float push_up = 0.0f, push_down = 0.0f;
		for (int lz = min_lz; lz <= max_lz; ++lz) {
			float vcz = gp.z + (lz + 0.5f) * voxel_scale;
			for (int lx = min_lx; lx <= max_lx; ++lx) {
				float vcx = gp.x + (lx + 0.5f) * voxel_scale;
				for (int ly = min_ly; ly <= max_ly; ++ly) {
					if (!is_solid_voxel_fast(ids_r, lx, ly, lz)) continue;
					Vector3 rel(cur_c.x - vcx, cur_c.y - (gp.y + (ly + 0.5f) * voxel_scale), cur_c.z - vcz);
					if (std::fabs(rel.x) >= wx + hv || std::fabs(rel.y) >= wy + hv || std::fabs(rel.z) >= wz + hv) continue;
					Vector3 loc = cyd_b_inv(box_basis, Vector3(-rel.x, -rel.y, -rel.z));
					if (std::fabs(loc.x) >= lim_x || std::fabs(loc.y) >= lim_y || std::fabs(loc.z) >= lim_z) continue;
					float ov_y = (wy + hv) - std::fabs(rel.y), ov_x = (wx + hv) - std::fabs(rel.x), ov_z = (wz + hv) - std::fabs(rel.z);
					if (ov_y <= MIN(ov_x, ov_z) + 0.015f) {
						if (rel.y >= 0.0f && !is_solid_voxel_fast(ids_r, lx, ly + 1, lz)) push_up = MAX(push_up, ov_y + skin);
						else if (rel.y < 0.0f && !is_solid_voxel_fast(ids_r, lx, ly - 1, lz)) push_down = MAX(push_down, ov_y + skin);
					}
				}
			}
		}
		cur_c.y += (push_up - push_down);
	}
	float max_px = 0.0f, max_nx = 0.0f, max_pz = 0.0f, max_nz = 0.0f;
	for (int lz = min_lz; lz <= max_lz; ++lz) {
		float vcz = gp.z + (lz + 0.5f) * voxel_scale;
		for (int lx = min_lx; lx <= max_lx; ++lx) {
			float vcx = gp.x + (lx + 0.5f) * voxel_scale;
			for (int ly = min_ly; ly <= max_ly; ++ly) {
				if (gp.y + (ly + 1) * voxel_scale <= min_world_y + 0.002f || !is_solid_voxel_fast(ids_r, lx, ly, lz)) continue;
				Vector3 rel(cur_c.x - vcx, cur_c.y - (gp.y + (ly + 0.5f) * voxel_scale), cur_c.z - vcz);
				if (std::fabs(rel.x) >= wx + hv || std::fabs(rel.y) >= wy + hv || std::fabs(rel.z) >= wz + hv) continue;
				Vector3 loc = cyd_b_inv(box_basis, Vector3(-rel.x, -rel.y, -rel.z));
				if (std::fabs(loc.x) >= lim_x || std::fabs(loc.y) >= lim_y || std::fabs(loc.z) >= lim_z) continue;
				float ov_x = (wx + hv) - std::fabs(rel.x), ov_z = (wz + hv) - std::fabs(rel.z);
				int dx = (rel.x >= 0.0f) ? 1 : -1, dz = (rel.z >= 0.0f) ? 1 : -1;
				bool free_x = !is_solid_voxel_fast(ids_r, lx + dx, ly, lz), free_z = !is_solid_voxel_fast(ids_r, lx, ly, lz + dz);
				bool use_x = (free_x && !free_z) ? true : ((free_z && !free_x) ? false : (ov_x <= ov_z));
				if (use_x) { float p = CLAMP(ov_x + skin, 0.0f, 0.18f); if (dx > 0) max_px = MAX(max_px, p); else max_nx = MAX(max_nx, p); }
				else { float p = CLAMP(ov_z + skin, 0.0f, 0.18f); if (dz > 0) max_pz = MAX(max_pz, p); else max_nz = MAX(max_nz, p); }
			}
		}
	}
	cur_c.x += (max_px - max_nx); cur_c.z += (max_pz - max_nz);
	return cur_c - box_center;
}

Dictionary VoxelBody3D::resolve_debris_voxels_world_v3(Vector3 piv_pos, Basis piv_basis, Vector3 half_ext, float frag_scale, PackedInt32Array local_voxels_packed, float skin) const {
	Vector3 gp = get_world_origin_safe(), cur_pos = piv_pos;
	float hr = frag_scale * 0.5f;
	Vector3 v_ext((std::fabs(piv_basis.rows[0].x)+std::fabs(piv_basis.rows[0].y)+std::fabs(piv_basis.rows[0].z))*hr + skin,
	              (std::fabs(piv_basis.rows[1].x)+std::fabs(piv_basis.rows[1].y)+std::fabs(piv_basis.rows[1].z))*hr + skin,
	              (std::fabs(piv_basis.rows[2].x)+std::fabs(piv_basis.rows[2].y)+std::fabs(piv_basis.rows[2].z))*hr + skin);
	bool hit_floor = false, hit_ceiling = false, hit_wall = false;
	int floor_support_count = 0;
	float max_floor_top_y = -9999.0f, max_lift_y = 0.0f, max_drop_y = 0.0f;
	Vector3 wall_norm(0, 0, 0), wall_pt = cur_pos;
	const uint8_t* ids_r = voxel_ids.ptr(); const int32_t* vox_r = local_voxels_packed.ptr();
	int count = local_voxels_packed.size() / 4;
	float inset_x = MIN(v_ext.x * 0.45f, 0.022f);
	float inset_z = MIN(v_ext.z * 0.45f, 0.022f);
	for (int i = 0; i < count; ++i) {
		Vector3 loc_c((vox_r[i*4]+0.5f)*frag_scale - half_ext.x, (vox_r[i*4+1]+0.5f)*frag_scale - half_ext.y, (vox_r[i*4+2]+0.5f)*frag_scale - half_ext.z);
		Vector3 vw = cur_pos + cyd_b_mul(piv_basis, loc_c);
		float bot_y = vw.y - v_ext.y; int ly_bot = (int)std::floor((bot_y - gp.y) / voxel_scale);
		int lx0 = MAX(0, (int)std::floor((vw.x - v_ext.x + inset_x - gp.x) / voxel_scale));
		int lx1 = MIN(size_x - 1, (int)std::floor((vw.x + v_ext.x - inset_x - gp.x) / voxel_scale));
		int lz0 = MAX(0, (int)std::floor((vw.z - v_ext.z + inset_z - gp.z) / voxel_scale));
		int lz1 = MIN(size_z - 1, (int)std::floor((vw.z + v_ext.z - inset_z - gp.z) / voxel_scale));
		if (ly_bot >= 0 && ly_bot < size_y - 1) {
			bool vox_has_floor = false;
			for (int lzt = lz0; lzt <= lz1; ++lzt) {
				for (int lxt = lx0; lxt <= lx1; ++lxt) {
					uint8_t fp_id = ids_r[get_index(lxt, ly_bot, lzt)];
					if (is_solid_voxel_fast(ids_r, lxt, ly_bot, lzt) && !(count >= 200 && fp_id == 35) && !is_solid_voxel_fast(ids_r, lxt, ly_bot + 1, lzt)) {
						float top_y = gp.y + (ly_bot + 1) * voxel_scale, req_lift = top_y - bot_y;
						if (req_lift > 0.0f && req_lift <= 0.48f) {
							if (req_lift > max_lift_y) max_lift_y = req_lift;
							hit_floor = true; vox_has_floor = true; if (top_y > max_floor_top_y) max_floor_top_y = top_y;
						}
					}
				}
			}
			if (vox_has_floor) floor_support_count++;
		}
		float top_pt_y = vw.y + v_ext.y; int ly_top = (int)std::floor((top_pt_y - gp.y) / voxel_scale);
		if (ly_top >= 1 && ly_top < size_y) {
			for (int lzt = lz0; lzt <= lz1; ++lzt) {
				for (int lxt = lx0; lxt <= lx1; ++lxt) {
					uint8_t cp_id = ids_r[get_index(lxt, ly_top, lzt)];
					if (is_solid_voxel_fast(ids_r, lxt, ly_top, lzt) && !(count >= 200 && cp_id == 35) && !is_solid_voxel_fast(ids_r, lxt, ly_top - 1, lzt)) {
						float req_drop = top_pt_y - (gp.y + ly_top * voxel_scale);
						if (req_drop > 0.0f && req_drop <= 0.48f) {
							if (req_drop > max_drop_y) max_drop_y = req_drop;
							hit_ceiling = true;
						}
					}
				}
			}
		}
	}
	cur_pos.y += (max_lift_y - max_drop_y);

	PackedVector3Array impact_pts;
	PackedInt32Array impact_pids;
	PackedInt32Array impact_locals;
	auto record_impact = [&](const Vector3& w_pt, uint8_t w_pid, int lx_v, int ly_v, int lz_v, int v_pid) {
		if (impact_pts.size() >= 16) return;
		for (int k = 0; k < impact_pts.size(); ++k) {
			if (impact_pts[k].distance_squared_to(w_pt) < 0.1225f) return;
		}
		impact_pts.push_back(w_pt);
		impact_pids.push_back((int)w_pid);
		impact_locals.push_back(lx_v);
		impact_locals.push_back(ly_v);
		impact_locals.push_back(lz_v);
		impact_locals.push_back(v_pid);
	};

	float total_px = 0.0f, total_nx = 0.0f, total_pz = 0.0f, total_nz = 0.0f, total_py = 0.0f;
	for (int pass = 0; pass < 3; ++pass) {
		float push_px = 0.0f, push_nx = 0.0f, push_pz = 0.0f, push_nz = 0.0f, push_py = 0.0f;
		for (int i = 0; i < count; ++i) {
			int lv_x = vox_r[i*4], lv_y = vox_r[i*4+1], lv_z = vox_r[i*4+2], lv_pid = vox_r[i*4+3];
			Vector3 loc_c((lv_x+0.5f)*frag_scale - half_ext.x, (lv_y+0.5f)*frag_scale - half_ext.y, (lv_z+0.5f)*frag_scale - half_ext.z);
			Vector3 vw = cur_pos + cyd_b_mul(piv_basis, loc_c);
			int lx0 = MAX(0, (int)std::floor((vw.x - v_ext.x - gp.x) / voxel_scale));
			int lx1 = MIN(size_x - 1, (int)std::floor((vw.x + v_ext.x - gp.x) / voxel_scale));
			int ly0 = MAX(0, (int)std::floor((vw.y - v_ext.y - gp.y) / voxel_scale));
			int ly1 = MIN(size_y - 1, (int)std::floor((vw.y + v_ext.y - gp.y) / voxel_scale));
			int lz0 = MAX(0, (int)std::floor((vw.z - v_ext.z - gp.z) / voxel_scale));
			int lz1 = MIN(size_z - 1, (int)std::floor((vw.z + v_ext.z - gp.z) / voxel_scale));
			for (int lz = lz0; lz <= lz1; ++lz) {
				float wz0 = gp.z + lz * voxel_scale, wz1 = wz0 + voxel_scale;
				float ov_z = MIN(vw.z + v_ext.z, wz1) - MAX(vw.z - v_ext.z, wz0);
				if (ov_z <= 0.0012f) continue;
				for (int ly = ly0; ly <= ly1; ++ly) {
					float wy0 = gp.y + ly * voxel_scale, wy1 = wy0 + voxel_scale;
					float ov_y = MIN(vw.y + v_ext.y, wy1) - MAX(vw.y - v_ext.y, wy0);
					if (ov_y <= 0.0012f) continue;
					for (int lx = lx0; lx <= lx1; ++lx) {
						if (!is_solid_voxel_fast(ids_r, lx, ly, lz)) continue;
						uint8_t hit_wpid = ids_r[get_index(lx, ly, lz)];
						if (count >= 200 && hit_wpid == 35) continue;
						float wx0 = gp.x + lx * voxel_scale, wx1 = wx0 + voxel_scale;
						float ov_x = MIN(vw.x + v_ext.x, wx1) - MAX(vw.x - v_ext.x, wx0);
						if (ov_x <= 0.0012f) continue;

						if (pass == 0) {
							record_impact(Vector3((wx0 + wx1) * 0.5f, (wy0 + wy1) * 0.5f, (wz0 + wz1) * 0.5f), hit_wpid, lv_x, lv_y, lv_z, lv_pid);
						}

						float req_px = (!is_solid_voxel_fast(ids_r, lx + 1, ly, lz)) ? (wx1 - (vw.x - v_ext.x)) : 999.0f;
						float req_nx = (!is_solid_voxel_fast(ids_r, lx - 1, ly, lz)) ? ((vw.x + v_ext.x) - wx0) : 999.0f;
						float req_pz = (!is_solid_voxel_fast(ids_r, lx, ly, lz + 1)) ? (wz1 - (vw.z - v_ext.z)) : 999.0f;
						float req_nz = (!is_solid_voxel_fast(ids_r, lx, ly, lz - 1)) ? ((vw.z + v_ext.z) - wz0) : 999.0f;
						float req_py = (!is_solid_voxel_fast(ids_r, lx, ly + 1, lz)) ? (wy1 - (vw.y - v_ext.y)) : 999.0f;

						int best_axis = -1;
						float best_d = 999.0f;
						if (req_px > 0.0f && req_px <= 0.48f && req_px < best_d) { best_d = req_px; best_axis = 0; }
						if (req_nx > 0.0f && req_nx <= 0.48f && req_nx < best_d) { best_d = req_nx; best_axis = 1; }
						if (req_pz > 0.0f && req_pz <= 0.48f && req_pz < best_d) { best_d = req_pz; best_axis = 2; }
						if (req_nz > 0.0f && req_nz <= 0.48f && req_nz < best_d) { best_d = req_nz; best_axis = 3; }
						if (best_axis == -1 && req_py > 0.0f && req_py <= 0.48f) { best_d = req_py; best_axis = 4; }
						else if (req_py > 0.0f && req_py <= 0.14f && (req_py + 0.015f) < best_d) { best_d = req_py; best_axis = 4; }

						if (best_axis == 0) {
							if (req_px > push_px) push_px = req_px;
							hit_wall = true; wall_norm.x += 1.0f; wall_pt = Vector3(wx1, vw.y, gp.z + (lz + 0.5f)*voxel_scale);
						} else if (best_axis == 1) {
							if (req_nx > push_nx) push_nx = req_nx;
							hit_wall = true; wall_norm.x -= 1.0f; wall_pt = Vector3(wx0, vw.y, gp.z + (lz + 0.5f)*voxel_scale);
						} else if (best_axis == 2) {
							if (req_pz > push_pz) push_pz = req_pz;
							hit_wall = true; wall_norm.z += 1.0f; wall_pt = Vector3(gp.x + (lx + 0.5f)*voxel_scale, vw.y, wz1);
						} else if (best_axis == 3) {
							if (req_nz > push_nz) push_nz = req_nz;
							hit_wall = true; wall_norm.z -= 1.0f; wall_pt = Vector3(gp.x + (lx + 0.5f)*voxel_scale, vw.y, wz0);
						} else if (best_axis == 4) {
							if (req_py > push_py) push_py = req_py;
							hit_floor = true;
							if (wy1 > max_floor_top_y) max_floor_top_y = wy1;
						}
					}
				}
			}
		}
		cur_pos.x += (push_px - push_nx);
		cur_pos.z += (push_pz - push_nz);
		cur_pos.y += push_py;
		total_px += push_px; total_nx += push_nx; total_pz += push_pz; total_nz += push_nz; total_py += push_py;
		if ((push_px + push_nx + push_pz + push_nz + push_py) < 0.0002f) break;
	}

	float w_thr = (count > 64) ? 0.045f : 0.002f;
	bool is_wedged = (total_px > w_thr && total_nx > w_thr) || (total_pz > w_thr && total_nz > w_thr) || ((max_lift_y + total_py) > w_thr && max_drop_y > w_thr);

	auto count_solid_overlaps = [&](const Vector3& test_pos) -> int {
		int hits = 0;
		const float inset = 0.0035f;
		for (int i = 0; i < count; ++i) {
			Vector3 loc_c((vox_r[i*4]+0.5f)*frag_scale - half_ext.x, (vox_r[i*4+1]+0.5f)*frag_scale - half_ext.y, (vox_r[i*4+2]+0.5f)*frag_scale - half_ext.z);
			Vector3 vw = test_pos + cyd_b_mul(piv_basis, loc_c);
			int lx0 = MAX(0, (int)std::floor((vw.x - v_ext.x + inset - gp.x) / voxel_scale));
			int lx1 = MIN(size_x - 1, (int)std::floor((vw.x + v_ext.x - inset - gp.x) / voxel_scale));
			int ly0 = MAX(0, (int)std::floor((vw.y - v_ext.y + inset - gp.y) / voxel_scale));
			int ly1 = MIN(size_y - 1, (int)std::floor((vw.y + v_ext.y - inset - gp.y) / voxel_scale));
			int lz0 = MAX(0, (int)std::floor((vw.z - v_ext.z + inset - gp.z) / voxel_scale));
			int lz1 = MIN(size_z - 1, (int)std::floor((vw.z + v_ext.z - inset - gp.z) / voxel_scale));
			for (int lz = lz0; lz <= lz1; ++lz) {
				for (int ly = ly0; ly <= ly1; ++ly) {
					for (int lx = lx0; lx <= lx1; ++lx) {
						if (is_solid_voxel_fast(ids_r, lx, ly, lz)) hits++;
					}
				}
			}
		}
		return hits;
	};

	int rem_overlaps = (count > 0) ? count_solid_overlaps(cur_pos) : 0;
	if (!is_wedged && rem_overlaps > 0) {
		static const Vector3 kEscapeDirs[17] = {
			Vector3(1.0f, 0.0f, 0.0f), Vector3(-1.0f, 0.0f, 0.0f),
			Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 0.0f, -1.0f),
			Vector3(0.7071f, 0.0f, 0.7071f), Vector3(-0.7071f, 0.0f, 0.7071f),
			Vector3(0.7071f, 0.0f, -0.7071f), Vector3(-0.7071f, 0.0f, -0.7071f),
			Vector3(0.9239f, 0.3827f, 0.0f), Vector3(-0.9239f, 0.3827f, 0.0f),
			Vector3(0.0f, 0.3827f, 0.9239f), Vector3(0.0f, 0.3827f, -0.9239f),
			Vector3(0.6533f, 0.3827f, 0.6533f), Vector3(-0.6533f, 0.3827f, 0.6533f),
			Vector3(0.6533f, 0.3827f, -0.6533f), Vector3(-0.6533f, 0.3827f, -0.6533f),
			Vector3(0.0f, 1.0f, 0.0f)
		};
		static const float kEscapeRadii[5] = { 0.08f, 0.16f, 0.25f, 0.36f, 0.50f };
		bool escaped = false;
		for (int ri = 0; ri < 5 && !escaped; ++ri) {
			float rad = kEscapeRadii[ri];
			for (int di = 0; di < 17; ++di) {
				Vector3 cand = cur_pos + kEscapeDirs[di] * rad;
				if (count_solid_overlaps(cand) == 0) {
					Vector3 esc_v = cand - cur_pos;
					cur_pos = cand;
					hit_wall = true;
					rem_overlaps = 0;
					Vector3 horiz(esc_v.x, 0.0f, esc_v.z);
					if (horiz.length_squared() > 0.0004f) wall_norm += horiz.normalized();
					else if (esc_v.length_squared() > 0.0004f) wall_norm += esc_v.normalized();
					escaped = true;
					break;
				}
			}
		}
	}

	if (wall_norm.length_squared() > 0.001f) wall_norm = wall_norm.normalized();
	Vector3 floor_pt(cur_pos.x, max_floor_top_y, cur_pos.z);
	if (hit_floor && count > 0) {
		Vector3 fl_acc(0, 0, 0); int fl_n = 0;
		for (int i = 0; i < count; ++i) {
			Vector3 loc_c((vox_r[i*4]+0.5f)*frag_scale - half_ext.x, (vox_r[i*4+1]+0.5f)*frag_scale - half_ext.y, (vox_r[i*4+2]+0.5f)*frag_scale - half_ext.z);
			Vector3 vw = cur_pos + cyd_b_mul(piv_basis, loc_c);
			if (vw.y - v_ext.y <= max_floor_top_y + 0.015f) { fl_acc += Vector3(vw.x, max_floor_top_y, vw.z); fl_n++; }
		}
		if (fl_n > 0) floor_pt = fl_acc / (float)fl_n;
	}
	Dictionary res; res["pos"] = cur_pos; res["push"] = cur_pos - piv_pos; res["hit_floor"] = hit_floor; res["floor_y"] = max_floor_top_y;
	res["floor_support_count"] = floor_support_count; res["floor_hit_pt"] = floor_pt;
	res["hit_ceiling"] = hit_ceiling; res["hit_wall"] = hit_wall; res["wall_normal"] = wall_norm; res["wall_hit_pt"] = wall_pt; res["wedged"] = is_wedged;
	res["still_overlapping"] = (rem_overlaps > 0);
	res["impact_pts"] = impact_pts; res["impact_pids"] = impact_pids; res["impact_locals"] = impact_locals;
	return res;
}

PackedInt32Array VoxelBody3D::extract_surface_voxels_packed() const {
	PackedInt32Array out;
	if (voxel_ids.is_empty() || size_x <= 0 || size_y <= 0 || size_z <= 0) return out;
	const uint8_t* ids_r = voxel_ids.ptr();
	const int dx6[6] = {1,-1,0,0,0,0}, dy6[6] = {0,0,1,-1,0,0}, dz6[6] = {0,0,0,0,1,-1};
	int top_y = MIN(size_y - 1, max_filled_y);
	for (int z = 0; z < size_z; ++z) {
		for (int y = 0; y <= top_y; ++y) {
			for (int x = 0; x < size_x; ++x) {
				uint8_t pid = ids_r[get_index(x, y, z)];
				if (pid == 0 || pid == 52 || pid == 54 || pid == 55) continue;
				bool exposed = false;
				for (int d = 0; d < 6; ++d) {
					if (!is_solid_voxel_fast(ids_r, x + dx6[d], y + dy6[d], z + dz6[d])) {
						exposed = true;
						break;
					}
				}
				if (exposed) {
					out.push_back(x); out.push_back(y); out.push_back(z); out.push_back((int)pid);
				}
			}
		}
	}
	return out;
}

bool VoxelBody3D::check_point_in_body_v3(Vector3 world_pt, Vector3 body_pos, Basis body_basis, Vector3 body_he) const {
	if (voxel_ids.is_empty() || voxel_scale <= 0.0f) return false;
	Vector3 wx(std::fabs(body_basis.rows[0].x)*body_he.x + std::fabs(body_basis.rows[0].y)*body_he.y + std::fabs(body_basis.rows[0].z)*body_he.z + 0.05f,
	           std::fabs(body_basis.rows[1].x)*body_he.x + std::fabs(body_basis.rows[1].y)*body_he.y + std::fabs(body_basis.rows[1].z)*body_he.z + 0.05f,
	           std::fabs(body_basis.rows[2].x)*body_he.x + std::fabs(body_basis.rows[2].y)*body_he.y + std::fabs(body_basis.rows[2].z)*body_he.z + 0.05f);
	if (std::fabs(world_pt.x - body_pos.x) > wx.x || std::fabs(world_pt.y - body_pos.y) > wx.y || std::fabs(world_pt.z - body_pos.z) > wx.z) return false;
	Vector3 loc = cyd_b_inv(body_basis, world_pt - body_pos) + body_he;
	int lx = (int)std::floor(loc.x / voxel_scale);
	int ly = (int)std::floor(loc.y / voxel_scale);
	int lz = (int)std::floor(loc.z / voxel_scale);
	return is_solid_voxel_fast(voxel_ids.ptr(), lx, ly, lz);
}

float VoxelBody3D::probe_body_floor_y_v3(float wx, float max_y, float wz, Vector3 body_pos, Basis body_basis, Vector3 body_he) const {
	if (voxel_ids.is_empty() || voxel_scale <= 0.0f) return -999.0f;
	float box_wx = std::fabs(body_basis.rows[0].x)*body_he.x + std::fabs(body_basis.rows[0].y)*body_he.y + std::fabs(body_basis.rows[0].z)*body_he.z + 0.08f;
	float box_wy = std::fabs(body_basis.rows[1].x)*body_he.x + std::fabs(body_basis.rows[1].y)*body_he.y + std::fabs(body_basis.rows[1].z)*body_he.z + 0.08f;
	float box_wz = std::fabs(body_basis.rows[2].x)*body_he.x + std::fabs(body_basis.rows[2].y)*body_he.y + std::fabs(body_basis.rows[2].z)*body_he.z + 0.08f;
	if (std::fabs(wx - body_pos.x) > box_wx || std::fabs(wz - body_pos.z) > box_wz) return -999.0f;
	if (max_y < body_pos.y - box_wy) return -999.0f;

	float min_scan_y = MAX(body_pos.y - box_wy, max_y - 2.0f);
	float max_scan_y = MIN(body_pos.y + box_wy, max_y);
	if (min_scan_y > max_scan_y) return -999.0f;

	float hr = voxel_scale * 0.5f;
	Vector3 v_ext((std::fabs(body_basis.rows[0].x)+std::fabs(body_basis.rows[0].y)+std::fabs(body_basis.rows[0].z))*hr,
	              (std::fabs(body_basis.rows[1].x)+std::fabs(body_basis.rows[1].y)+std::fabs(body_basis.rows[1].z))*hr,
	              (std::fabs(body_basis.rows[2].x)+std::fabs(body_basis.rows[2].y)+std::fabs(body_basis.rows[2].z))*hr);
	Vector3 loc_a = cyd_b_inv(body_basis, Vector3(wx, min_scan_y, wz) - body_pos) + body_he;
	Vector3 loc_b = cyd_b_inv(body_basis, Vector3(wx, max_scan_y, wz) - body_pos) + body_he;
	float pad_loc = (voxel_scale * 1.2f) / voxel_scale;
	int lx0 = MAX(0, (int)std::floor(MIN(loc_a.x, loc_b.x) / voxel_scale - 1.2f));
	int lx1 = MIN(size_x - 1, (int)std::floor(MAX(loc_a.x, loc_b.x) / voxel_scale + 1.2f));
	int ly0 = MAX(0, (int)std::floor(MIN(loc_a.y, loc_b.y) / voxel_scale - 1.2f));
	int ly1 = MIN(MIN(size_y - 1, max_filled_y), (int)std::floor(MAX(loc_a.y, loc_b.y) / voxel_scale + 1.2f));
	int lz0 = MAX(0, (int)std::floor(MIN(loc_a.z, loc_b.z) / voxel_scale - 1.2f));
	int lz1 = MIN(size_z - 1, (int)std::floor(MAX(loc_a.z, loc_b.z) / voxel_scale + 1.2f));
	(void)pad_loc;
	if (lx0 > lx1 || ly0 > ly1 || lz0 > lz1) return -999.0f;

	const uint8_t* ids_r = voxel_ids.ptr();
	float best_top = -999.0f;
	for (int lz = lz0; lz <= lz1; ++lz) {
		for (int ly = ly0; ly <= ly1; ++ly) {
			for (int lx = lx0; lx <= lx1; ++lx) {
				if (!is_solid_voxel_fast(ids_r, lx, ly, lz)) continue;
				Vector3 loc_c((lx + 0.5f)*voxel_scale - body_he.x, (ly + 0.5f)*voxel_scale - body_he.y, (lz + 0.5f)*voxel_scale - body_he.z);
				Vector3 vw = body_pos + cyd_b_mul(body_basis, loc_c);
				if (std::fabs(wx - vw.x) <= v_ext.x + 0.02f && std::fabs(wz - vw.z) <= v_ext.z + 0.02f) {
					float top_y = vw.y + v_ext.y;
					if (top_y <= max_y + 0.02f && top_y > best_top) best_top = top_y;
				}
			}
		}
	}
	return best_top;
}

Dictionary VoxelBody3D::resolve_cylinder_vs_body_v3(Vector3 cyl_feet_pos, float cyl_radius, float cyl_height, Vector3 body_pos, Basis body_basis, Vector3 body_he) const {
	Dictionary res;
	res["colliding"] = false; res["push"] = Vector3(0, 0, 0); res["hit_pt"] = cyl_feet_pos; res["top_y"] = -999.0f; res["hit_pid"] = 0;
	if (voxel_ids.is_empty() || voxel_scale <= 0.0f || cyl_radius <= 0.0f || cyl_height <= 0.0f) return res;

	float box_wx = std::fabs(body_basis.rows[0].x)*body_he.x + std::fabs(body_basis.rows[0].y)*body_he.y + std::fabs(body_basis.rows[0].z)*body_he.z + cyl_radius + 0.08f;
	float box_wy = std::fabs(body_basis.rows[1].x)*body_he.x + std::fabs(body_basis.rows[1].y)*body_he.y + std::fabs(body_basis.rows[1].z)*body_he.z + 0.08f;
	float box_wz = std::fabs(body_basis.rows[2].x)*body_he.x + std::fabs(body_basis.rows[2].y)*body_he.y + std::fabs(body_basis.rows[2].z)*body_he.z + cyl_radius + 0.08f;
	if (std::fabs(cyl_feet_pos.x - body_pos.x) > box_wx || std::fabs(cyl_feet_pos.z - body_pos.z) > box_wz) return res;
	if (cyl_feet_pos.y + cyl_height < body_pos.y - box_wy || cyl_feet_pos.y > body_pos.y + box_wy) return res;

	float hr = voxel_scale * 0.5f;
	Vector3 v_ext((std::fabs(body_basis.rows[0].x)+std::fabs(body_basis.rows[0].y)+std::fabs(body_basis.rows[0].z))*hr,
	              (std::fabs(body_basis.rows[1].x)+std::fabs(body_basis.rows[1].y)+std::fabs(body_basis.rows[1].z))*hr,
	              (std::fabs(body_basis.rows[2].x)+std::fabs(body_basis.rows[2].y)+std::fabs(body_basis.rows[2].z))*hr);
	const uint8_t* ids_r = voxel_ids.ptr();

	float cur_cx = cyl_feet_pos.x, cur_cz = cyl_feet_pos.z;
	bool any_hit = false;
	float max_top_y = -999.0f;
	Vector3 best_hit_pt = cyl_feet_pos;
	int best_pid = 0;
	float deepest_pen = 0.0f;
	float esc_bx = -body_basis.rows[1].z, esc_bz = body_basis.rows[1].x;
	if (esc_bx * esc_bx + esc_bz * esc_bz < 1e-4f) { esc_bx = 1.0f; esc_bz = 0.0f; }

	for (int pass = 0; pass < 4; ++pass) {
		float min_lx_f = 1e9f, min_ly_f = 1e9f, min_lz_f = 1e9f;
		float max_lx_f = -1e9f, max_ly_f = -1e9f, max_lz_f = -1e9f;
		float margin = cyl_radius + 0.08f;
		for (int sy_i = 0; sy_i <= 1; ++sy_i) {
			float yw = cyl_feet_pos.y + (sy_i ? cyl_height : 0.0f);
			for (int sz_i = -1; sz_i <= 1; sz_i += 2) {
				for (int sx_i = -1; sx_i <= 1; sx_i += 2) {
					Vector3 cp = cyd_b_inv(body_basis, Vector3(cur_cx + sx_i * margin, yw, cur_cz + sz_i * margin) - body_pos) + body_he;
					if (cp.x < min_lx_f) min_lx_f = cp.x;
					if (cp.x > max_lx_f) max_lx_f = cp.x;
					if (cp.y < min_ly_f) min_ly_f = cp.y;
					if (cp.y > max_ly_f) max_ly_f = cp.y;
					if (cp.z < min_lz_f) min_lz_f = cp.z;
					if (cp.z > max_lz_f) max_lz_f = cp.z;
				}
			}
		}
		int lx0 = MAX(0, (int)std::floor(min_lx_f / voxel_scale));
		int lx1 = MIN(size_x - 1, (int)std::floor(max_lx_f / voxel_scale));
		int ly0 = MAX(0, (int)std::floor(min_ly_f / voxel_scale));
		int ly1 = MIN(MIN(size_y - 1, max_filled_y), (int)std::floor(max_ly_f / voxel_scale));
		int lz0 = MAX(0, (int)std::floor(min_lz_f / voxel_scale));
		int lz1 = MIN(size_z - 1, (int)std::floor(max_lz_f / voxel_scale));
		if (lx0 > lx1 || ly0 > ly1 || lz0 > lz1) break;

		float max_px = 0.0f, max_nx = 0.0f, max_pz = 0.0f, max_nz = 0.0f;
		float sum_nx = 0.0f, sum_nz = 0.0f;
		bool pass_hit = false;
		for (int lz = lz0; lz <= lz1; ++lz) {
			float vz0 = lz * voxel_scale, vz1 = vz0 + voxel_scale;
			for (int ly = ly0; ly <= ly1; ++ly) {
				float vy0 = ly * voxel_scale, vy1 = vy0 + voxel_scale;
				for (int lx = lx0; lx <= lx1; ++lx) {
					uint8_t pid = ids_r[get_index(lx, ly, lz)];
					if (pid == 0 || pid == 52 || pid == 54 || pid == 55) continue;
					Vector3 loc_c((lx + 0.5f)*voxel_scale - body_he.x, (ly + 0.5f)*voxel_scale - body_he.y, (lz + 0.5f)*voxel_scale - body_he.z);
					Vector3 vw = body_pos + cyd_b_mul(body_basis, loc_c);
					float v_top = vw.y + v_ext.y, v_bot = vw.y - v_ext.y;
					if (v_top <= cyl_feet_pos.y + 0.002f || v_bot >= cyl_feet_pos.y + cyl_height - 0.002f) continue;
					if (std::fabs(cur_cx - vw.x) > cyl_radius + v_ext.x + 0.02f || std::fabs(cur_cz - vw.z) > cyl_radius + v_ext.z + 0.02f) continue;
					if (v_top > max_top_y && v_top <= cyl_feet_pos.y + 0.58f) max_top_y = v_top;

					float vx0 = lx * voxel_scale, vx1 = vx0 + voxel_scale;
					float ys_a = MAX(cyl_feet_pos.y + 0.015f, v_bot);
					float ys_b = MIN(cyl_feet_pos.y + cyl_height - 0.015f, v_top);
					float ys_samples[3] = { ys_a, (ys_a + ys_b) * 0.5f, ys_b };
					for (int si = 0; si < 3; ++si) {
						Vector3 p_loc = cyd_b_inv(body_basis, Vector3(cur_cx, ys_samples[si], cur_cz) - body_pos) + body_he;
						Vector3 q_loc(CLAMP(p_loc.x, vx0, vx1), CLAMP(p_loc.y, vy0, vy1), CLAMP(p_loc.z, vz0, vz1));
						Vector3 q_w = body_pos + cyd_b_mul(body_basis, q_loc - body_he);
						if (q_w.y <= cyl_feet_pos.y + 0.002f || q_w.y >= cyl_feet_pos.y + cyl_height - 0.002f) continue;
						float dx = cur_cx - q_w.x, dz = cur_cz - q_w.z;
						float d_sq = dx * dx + dz * dz;
						if (d_sq < cyl_radius * cyl_radius) {
							float d_len = std::sqrt(d_sq);
							float pen = (cyl_radius - d_len) + 0.002f;
							float nx = 0.0f, nz = 0.0f;
							if (d_len > 1e-4f) {
								nx = dx / d_len; nz = dz / d_len;
								sum_nx += nx * pen; sum_nz += nz * pen;
							} else {
								Vector3 dc = Vector3(cur_cx - vw.x, 0.0f, cur_cz - vw.z);
								float dcl = dc.length();
								if (dcl > 1e-4f) { nx = dc.x / dcl; nz = dc.z / dcl; sum_nx += nx * pen; sum_nz += nz * pen; }
								else { nx = esc_bx; nz = esc_bz; }
							}
							any_hit = true; pass_hit = true;
							if (pen > deepest_pen) { deepest_pen = pen; best_hit_pt = q_w; best_pid = pid; }
							float px_v = nx * pen, pz_v = nz * pen;
							if (px_v > 0.0f) max_px = MAX(max_px, px_v);
							else max_nx = MAX(max_nx, -px_v);
							if (pz_v > 0.0f) max_pz = MAX(max_pz, pz_v);
							else max_nz = MAX(max_nz, -pz_v);
						}
					}
				}
			}
		}
		if (!pass_hit) break;
		float pref_x = sum_nx, pref_z = sum_nz;
		if (pref_x * pref_x + pref_z * pref_z < 1e-4f) {
			pref_x = cur_cx - body_pos.x; pref_z = cur_cz - body_pos.z;
			if (pref_x * pref_x + pref_z * pref_z < 1e-4f) { pref_x = esc_bx; pref_z = esc_bz; }
		}
		float dx_step = (max_px > 0.0f && max_nx > 0.0f) ? ((pref_x >= 0.0f) ? max_px : -max_nx) : (max_px - max_nx);
		float dz_step = (max_pz > 0.0f && max_nz > 0.0f) ? ((pref_z >= 0.0f) ? max_pz : -max_nz) : (max_pz - max_nz);
		cur_cx += dx_step; cur_cz += dz_step;
		if (dx_step * dx_step + dz_step * dz_step < 1e-7f) break;
	}
	res["colliding"] = any_hit;
	res["push"] = Vector3(cur_cx - cyl_feet_pos.x, 0.0f, cur_cz - cyl_feet_pos.z);
	res["hit_pt"] = best_hit_pt;
	res["top_y"] = max_top_y;
	res["hit_pid"] = best_pid;
	return res;
}

Dictionary VoxelBody3D::resolve_body_pair_v3(Vector3 pos1, Basis b1, Vector3 he1, float fs1, Object* body1_obj, PackedInt32Array surf1_packed, Vector3 pos2, Basis b2, Vector3 he2, float fs2, Object* body2_obj, PackedInt32Array surf2_packed, float skin) {
	VoxelBody3D* vb1 = Object::cast_to<VoxelBody3D>(body1_obj);
	VoxelBody3D* vb2 = Object::cast_to<VoxelBody3D>(body2_obj);
	if (!vb1 || !vb2) {
		return resolve_debris_pair_v3(pos1, b1, he1, fs1, surf1_packed, pos2, b2, he2, fs2, surf2_packed, skin);
	}
	Dictionary res;
	Vector3 box1(std::fabs(b1.rows[0].x)*he1.x + std::fabs(b1.rows[0].y)*he1.y + std::fabs(b1.rows[0].z)*he1.z + skin, std::fabs(b1.rows[1].x)*he1.x + std::fabs(b1.rows[1].y)*he1.y + std::fabs(b1.rows[1].z)*he1.z + skin, std::fabs(b1.rows[2].x)*he1.x + std::fabs(b1.rows[2].y)*he1.y + std::fabs(b1.rows[2].z)*he1.z + skin);
	Vector3 box2(std::fabs(b2.rows[0].x)*he2.x + std::fabs(b2.rows[0].y)*he2.y + std::fabs(b2.rows[0].z)*he2.z + skin, std::fabs(b2.rows[1].x)*he2.x + std::fabs(b2.rows[1].y)*he2.y + std::fabs(b2.rows[1].z)*he2.z + skin, std::fabs(b2.rows[2].x)*he2.x + std::fabs(b2.rows[2].y)*he2.y + std::fabs(b2.rows[2].z)*he2.z + skin);
	Vector3 cdiff = pos1 - pos2;
	if (std::fabs(cdiff.x) >= box1.x + box2.x || std::fabs(cdiff.y) >= box1.y + box2.y || std::fabs(cdiff.z) >= box1.z + box2.z) {
		res["colliding"] = false; return res;
	}

	bool iterate_first = (surf1_packed.size() <= surf2_packed.size());
	const PackedInt32Array& iter_surf = iterate_first ? surf1_packed : surf2_packed;
	VoxelBody3D* grid_vb = iterate_first ? vb2 : vb1;
	Vector3 pos_it = iterate_first ? pos1 : pos2, pos_gr = iterate_first ? pos2 : pos1;
	Basis b_it = iterate_first ? b1 : b2, b_gr = iterate_first ? b2 : b1;
	Vector3 he_it = iterate_first ? he1 : he2, he_gr = iterate_first ? he2 : he1;
	float fs_it = iterate_first ? fs1 : fs2, fs_gr = iterate_first ? fs2 : fs1;

	float hr_it = fs_it * 0.5f, hr_gr = fs_gr * 0.5f;
	Vector3 ext_it((std::fabs(b_it.rows[0].x)+std::fabs(b_it.rows[0].y)+std::fabs(b_it.rows[0].z))*hr_it + skin*0.5f,
	               (std::fabs(b_it.rows[1].x)+std::fabs(b_it.rows[1].y)+std::fabs(b_it.rows[1].z))*hr_it + skin*0.5f,
	               (std::fabs(b_it.rows[2].x)+std::fabs(b_it.rows[2].y)+std::fabs(b_it.rows[2].z))*hr_it + skin*0.5f);
	Vector3 ext_gr((std::fabs(b_gr.rows[0].x)+std::fabs(b_gr.rows[0].y)+std::fabs(b_gr.rows[0].z))*hr_gr + skin*0.5f,
	               (std::fabs(b_gr.rows[1].x)+std::fabs(b_gr.rows[1].y)+std::fabs(b_gr.rows[1].z))*hr_gr + skin*0.5f,
	               (std::fabs(b_gr.rows[2].x)+std::fabs(b_gr.rows[2].y)+std::fabs(b_gr.rows[2].z))*hr_gr + skin*0.5f);
	Vector3 sum_ext = ext_it + ext_gr;
	// Extent of one iter voxel in grid_vb local axes:
	Basis rel_b = b_gr.transposed() * b_it;
	float it_in_gr_x = (std::fabs(rel_b.rows[0].x)+std::fabs(rel_b.rows[0].y)+std::fabs(rel_b.rows[0].z))*hr_it + skin + 0.005f;
	float it_in_gr_y = (std::fabs(rel_b.rows[1].x)+std::fabs(rel_b.rows[1].y)+std::fabs(rel_b.rows[1].z))*hr_it + skin + 0.005f;
	float it_in_gr_z = (std::fabs(rel_b.rows[2].x)+std::fabs(rel_b.rows[2].y)+std::fabs(rel_b.rows[2].z))*hr_it + skin + 0.005f;

	const uint8_t* gr_ids = grid_vb->voxel_ids.ptr();
	int gs_x = grid_vb->size_x, gs_y = grid_vb->size_y, gs_z = grid_vb->size_z;
	int gr_max_y = MIN(gs_y - 1, grid_vb->max_filled_y);
	int c_it = iter_surf.size() / 4;
	const int32_t* v_it = iter_surf.ptr();

	float max_pen = 0.0f, support_top_y = -9999.0f;
	Vector3 best_norm(0, 1, 0), contact_pt = (pos1 + pos2) * 0.5f;
	bool any_hit = false;
	PackedInt32Array hits1, hits2;

	Vector3 box_gr = iterate_first ? box2 : box1;
	for (int i = 0; i < c_it; ++i) {
		int ix = v_it[i*4], iy = v_it[i*4+1], iz = v_it[i*4+2], ipid = v_it[i*4+3];
		Vector3 p_it = pos_it + cyd_b_mul(b_it, Vector3((ix+0.5f)*fs_it - he_it.x, (iy+0.5f)*fs_it - he_it.y, (iz+0.5f)*fs_it - he_it.z));
		if (std::fabs(p_it.x - pos_gr.x) >= box_gr.x + ext_it.x || std::fabs(p_it.y - pos_gr.y) >= box_gr.y + ext_it.y || std::fabs(p_it.z - pos_gr.z) >= box_gr.z + ext_it.z) continue;
		Vector3 loc_gr = cyd_b_inv(b_gr, p_it - pos_gr) + he_gr;
		int gx0 = MAX(0, (int)std::floor((loc_gr.x - it_in_gr_x) / fs_gr));
		int gx1 = MIN(gs_x - 1, (int)std::floor((loc_gr.x + it_in_gr_x) / fs_gr));
		int gy0 = MAX(0, (int)std::floor((loc_gr.y - it_in_gr_y) / fs_gr));
		int gy1 = MIN(gr_max_y, (int)std::floor((loc_gr.y + it_in_gr_y) / fs_gr));
		int gz0 = MAX(0, (int)std::floor((loc_gr.z - it_in_gr_z) / fs_gr));
		int gz1 = MIN(gs_z - 1, (int)std::floor((loc_gr.z + it_in_gr_z) / fs_gr));
		if (gx0 > gx1 || gy0 > gy1 || gz0 > gz1) continue;

		for (int gz = gz0; gz <= gz1; ++gz) {
			for (int gy = gy0; gy <= gy1; ++gy) {
				for (int gx = gx0; gx <= gx1; ++gx) {
					uint8_t gpid = gr_ids[gx + gs_x * (gy + gs_y * gz)];
					if (gpid == 0 || gpid == 52 || gpid == 54 || gpid == 55) continue;
					Vector3 p_gr = pos_gr + cyd_b_mul(b_gr, Vector3((gx+0.5f)*fs_gr - he_gr.x, (gy+0.5f)*fs_gr - he_gr.y, (gz+0.5f)*fs_gr - he_gr.z));
					Vector3 p1_w = iterate_first ? p_it : p_gr;
					Vector3 p2_w = iterate_first ? p_gr : p_it;
					Vector3 ext2_w = iterate_first ? ext_gr : ext_it;
					Vector3 diff = p1_w - p2_w;
					float ox = sum_ext.x - std::fabs(diff.x); if (ox <= 0.0f) continue;
					float oy = sum_ext.y - std::fabs(diff.y); if (oy <= 0.0f) continue;
					float oz = sum_ext.z - std::fabs(diff.z); if (oz <= 0.0f) continue;
					any_hit = true;
					float pen = MIN(ox, MIN(oy, oz));
					Vector3 nf(0, 0, 0);
					if (oy <= ox && oy <= oz) {
						nf = Vector3(0.0f, (diff.y >= 0.0f) ? 1.0f : -1.0f, 0.0f);
						if (diff.y >= 0.0f && p2_w.y + ext2_w.y > support_top_y) support_top_y = p2_w.y + ext2_w.y;
					}
					else if (ox <= oz) nf = Vector3((diff.x >= 0.0f) ? 1.0f : -1.0f, 0.0f, 0.0f);
					else nf = Vector3(0.0f, 0.0f, (diff.z >= 0.0f) ? 1.0f : -1.0f);
					if (pen > max_pen) { max_pen = pen; best_norm = nf; contact_pt = (p1_w + p2_w) * 0.5f; }
					if (hits1.size() < 48) {
						if (iterate_first) {
							hits1.push_back(ix); hits1.push_back(iy); hits1.push_back(iz); hits1.push_back(ipid);
							hits2.push_back(gx); hits2.push_back(gy); hits2.push_back(gz); hits2.push_back((int)gpid);
						} else {
							hits1.push_back(gx); hits1.push_back(gy); hits1.push_back(gz); hits1.push_back((int)gpid);
							hits2.push_back(ix); hits2.push_back(iy); hits2.push_back(iz); hits2.push_back(ipid);
						}
					}
				}
			}
		}
	}
	res["colliding"] = any_hit; res["normal"] = best_norm; res["penetration"] = max_pen + skin;
	res["contact_pt"] = contact_pt; res["support_top_y"] = support_top_y;
	res["hit_voxels_1"] = hits1; res["hit_voxels_2"] = hits2;
	return res;
}

float VoxelBody3D::compute_hand_surface_offset_v3(Basis piv_basis, Vector3 half_ext, float frag_scale, PackedInt32Array local_voxels_packed, Vector3 hand_dir, float skin) {
	Vector3 d = hand_dir.normalized();
	Vector3 bx(piv_basis.rows[0].x, piv_basis.rows[1].x, piv_basis.rows[2].x), by(piv_basis.rows[0].y, piv_basis.rows[1].y, piv_basis.rows[2].y), bz(piv_basis.rows[0].z, piv_basis.rows[1].z, piv_basis.rows[2].z);
	float single_proj = (std::fabs(bx.dot(d)) + std::fabs(by.dot(d)) + std::fabs(bz.dot(d))) * (frag_scale * 0.5f) + skin;
	int count = local_voxels_packed.size() / 4;
	if (count <= 0) return std::fabs(bx.dot(d))*half_ext.x + std::fabs(by.dot(d))*half_ext.y + std::fabs(bz.dot(d))*half_ext.z + skin;
	const int32_t* vox_r = local_voxels_packed.ptr(); float max_back = 0.0f;
	for (int i = 0; i < count; ++i) {
		Vector3 w_off = cyd_b_mul(piv_basis, Vector3((vox_r[i*4]+0.5f)*frag_scale - half_ext.x, (vox_r[i*4+1]+0.5f)*frag_scale - half_ext.y, (vox_r[i*4+2]+0.5f)*frag_scale - half_ext.z));
		float bp = (-w_off.x * d.x - w_off.y * d.y - w_off.z * d.z) + single_proj;
		if (bp > max_back) max_back = bp;
	}
	return MAX(frag_scale * 0.5f + skin, max_back);
}

Dictionary VoxelBody3D::resolve_debris_pair_v3(Vector3 pos1, Basis b1, Vector3 he1, float fs1, PackedInt32Array vox1_packed, Vector3 pos2, Basis b2, Vector3 he2, float fs2, PackedInt32Array vox2_packed, float skin) {
	Dictionary res;
	Vector3 box1(std::fabs(b1.rows[0].x)*he1.x + std::fabs(b1.rows[0].y)*he1.y + std::fabs(b1.rows[0].z)*he1.z + skin, std::fabs(b1.rows[1].x)*he1.x + std::fabs(b1.rows[1].y)*he1.y + std::fabs(b1.rows[1].z)*he1.z + skin, std::fabs(b1.rows[2].x)*he1.x + std::fabs(b1.rows[2].y)*he1.y + std::fabs(b1.rows[2].z)*he1.z + skin);
	Vector3 box2(std::fabs(b2.rows[0].x)*he2.x + std::fabs(b2.rows[0].y)*he2.y + std::fabs(b2.rows[0].z)*he2.z + skin, std::fabs(b2.rows[1].x)*he2.x + std::fabs(b2.rows[1].y)*he2.y + std::fabs(b2.rows[1].z)*he2.z + skin, std::fabs(b2.rows[2].x)*he2.x + std::fabs(b2.rows[2].y)*he2.y + std::fabs(b2.rows[2].z)*he2.z + skin);
	Vector3 cdiff = pos1 - pos2;
	if (std::fabs(cdiff.x) >= box1.x + box2.x || std::fabs(cdiff.y) >= box1.y + box2.y || std::fabs(cdiff.z) >= box1.z + box2.z) { res["colliding"] = false; return res; }
	float hr1 = fs1 * 0.5f, hr2 = fs2 * 0.5f;
	Vector3 ext1((std::fabs(b1.rows[0].x)+std::fabs(b1.rows[0].y)+std::fabs(b1.rows[0].z))*hr1 + skin*0.5f, (std::fabs(b1.rows[1].x)+std::fabs(b1.rows[1].y)+std::fabs(b1.rows[1].z))*hr1 + skin*0.5f, (std::fabs(b1.rows[2].x)+std::fabs(b1.rows[2].y)+std::fabs(b1.rows[2].z))*hr1 + skin*0.5f);
	Vector3 ext2((std::fabs(b2.rows[0].x)+std::fabs(b2.rows[0].y)+std::fabs(b2.rows[0].z))*hr2 + skin*0.5f, (std::fabs(b2.rows[1].x)+std::fabs(b2.rows[1].y)+std::fabs(b2.rows[1].z))*hr2 + skin*0.5f, (std::fabs(b2.rows[2].x)+std::fabs(b2.rows[2].y)+std::fabs(b2.rows[2].z))*hr2 + skin*0.5f);
	Vector3 sum_ext = ext1 + ext2;
	int c1 = vox1_packed.size() / 4, c2 = vox2_packed.size() / 4;
	const int32_t* v1 = vox1_packed.ptr(); const int32_t* v2 = vox2_packed.ptr();
	float max_pen = 0.0f, support_top_y = -9999.0f; Vector3 best_norm(0, 1, 0), contact_pt = (pos1 + pos2) * 0.5f; bool any_hit = false;
	for (int i = 0; i < c1; ++i) {
		Vector3 p1 = pos1 + cyd_b_mul(b1, Vector3((v1[i*4]+0.5f)*fs1 - he1.x, (v1[i*4+1]+0.5f)*fs1 - he1.y, (v1[i*4+2]+0.5f)*fs1 - he1.z));
		for (int j = 0; j < c2; ++j) {
			Vector3 p2 = pos2 + cyd_b_mul(b2, Vector3((v2[j*4]+0.5f)*fs2 - he2.x, (v2[j*4+1]+0.5f)*fs2 - he2.y, (v2[j*4+2]+0.5f)*fs2 - he2.z));
			Vector3 diff = p1 - p2;
			float ox = sum_ext.x - std::fabs(diff.x); if (ox <= 0.0f) continue;
			float oy = sum_ext.y - std::fabs(diff.y); if (oy <= 0.0f) continue;
			float oz = sum_ext.z - std::fabs(diff.z); if (oz <= 0.0f) continue;
			any_hit = true; float pen = MIN(ox, MIN(oy, oz)); Vector3 nf(0, 0, 0);
			if (oy <= ox && oy <= oz) { nf = Vector3(0.0f, (diff.y >= 0.0f) ? 1.0f : -1.0f, 0.0f); if (diff.y >= 0.0f && p2.y + ext2.y > support_top_y) support_top_y = p2.y + ext2.y; }
			else if (ox <= oz) nf = Vector3((diff.x >= 0.0f) ? 1.0f : -1.0f, 0.0f, 0.0f);
			else nf = Vector3(0.0f, 0.0f, (diff.z >= 0.0f) ? 1.0f : -1.0f);
			if (pen > max_pen) { max_pen = pen; best_norm = nf; contact_pt = (p1 + p2) * 0.5f; }
		}
	}
	res["colliding"] = any_hit; res["normal"] = best_norm; res["penetration"] = max_pen + skin; res["contact_pt"] = contact_pt; res["support_top_y"] = support_top_y;
	return res;
}

Dictionary VoxelBody3D::analyze_debris_body_v3(PackedInt32Array local_voxels_packed, Vector3i grid_size, float frag_scale, Vector3 half_ext) {
	const float INF_F = 99999.0f;
	Vector4 fb[6] = { Vector4(INF_F,-INF_F,INF_F,-INF_F), Vector4(INF_F,-INF_F,INF_F,-INF_F), Vector4(INF_F,-INF_F,INF_F,-INF_F), Vector4(INF_F,-INF_F,INF_F,-INF_F), Vector4(INF_F,-INF_F,INF_F,-INF_F), Vector4(INF_F,-INF_F,INF_F,-INF_F) };
	int count = local_voxels_packed.size() / 4; const int32_t* vox_r = local_voxels_packed.ptr();
	float hv = frag_scale * 0.5f, total_mass = 0.0f, ratio = frag_scale / 0.1f, vol_scale = CLAMP(ratio*ratio*ratio, 0.25f, 1.5f);
	int tx = MAX(0, MIN(1, grid_size.x - 1)), ty = MAX(0, MIN(1, grid_size.y - 1)), tz = MAX(0, MIN(1, grid_size.z - 1));
	Vector3 w_com(0, 0, 0);
	auto expand_fb = [](Vector4& b, float u0, float u1, float v0, float v1) { if (u0 < b.x) b.x = u0; if (u1 > b.y) b.y = u1; if (v0 < b.z) b.z = v0; if (v1 > b.w) b.w = v1; };
	for (int i = 0; i < count; ++i) {
		int lx = vox_r[i*4], ly = vox_r[i*4+1], lz = vox_r[i*4+2]; uint8_t pid = (uint8_t)CLAMP(vox_r[i*4+3], 0, 130);
		float px = (lx + 0.5f)*frag_scale - half_ext.x, py = (ly + 0.5f)*frag_scale - half_ext.y, pz = (lz + 0.5f)*frag_scale - half_ext.z;
		float vm = cyd_get_mat_mass_kg(pid) * vol_scale; total_mass += vm; w_com += Vector3(px, py, pz) * vm;
		if (ly <= ty) expand_fb(fb[0], px - hv, px + hv, pz - hv, pz + hv);
		if (ly >= grid_size.y - 1 - ty) expand_fb(fb[1], px - hv, px + hv, pz - hv, pz + hv);
		if (lx <= tx) expand_fb(fb[2], py - hv, py + hv, pz - hv, pz + hv);
		if (lx >= grid_size.x - 1 - tx) expand_fb(fb[3], py - hv, py + hv, pz - hv, pz + hv);
		if (lz <= tz) expand_fb(fb[4], px - hv, px + hv, py - hv, py + hv);
		if (lz >= grid_size.z - 1 - tz) expand_fb(fb[5], px - hv, px + hv, py - hv, py + hv);
	}
	float mass_kg = MAX(0.05f, total_mass); Vector3 com_off = (total_mass > 0.0001f) ? (w_com / total_mass) : Vector3(0, 0, 0);
	float ixx = 0.0f, iyy = 0.0f, izz = 0.0f;
	float cell_i = (frag_scale * frag_scale) / 6.0f;
	for (int i = 0; i < count; ++i) {
		int lx = vox_r[i*4], ly = vox_r[i*4+1], lz = vox_r[i*4+2]; uint8_t pid = (uint8_t)CLAMP(vox_r[i*4+3], 0, 130);
		float dx = (lx + 0.5f)*frag_scale - half_ext.x - com_off.x;
		float dy = (ly + 0.5f)*frag_scale - half_ext.y - com_off.y;
		float dz = (lz + 0.5f)*frag_scale - half_ext.z - com_off.z;
		float vm = cyd_get_mat_mass_kg(pid) * vol_scale;
		ixx += vm * (dy*dy + dz*dz + cell_i);
		iyy += vm * (dx*dx + dz*dz + cell_i);
		izz += vm * (dx*dx + dy*dy + cell_i);
	}
	Vector3 inertia_vec(MAX(0.0005f, ixx), MAX(0.0005f, iyy), MAX(0.0005f, izz));
	float inertia = MAX(0.002f, (inertia_vec.x + inertia_vec.y + inertia_vec.z) / 3.0f);
	Dictionary face_bounds; face_bounds[Vector3i(0,-1,0)] = fb[0]; face_bounds[Vector3i(0,1,0)] = fb[1]; face_bounds[Vector3i(-1,0,0)] = fb[2]; face_bounds[Vector3i(1,0,0)] = fb[3]; face_bounds[Vector3i(0,0,-1)] = fb[4]; face_bounds[Vector3i(0,0,1)] = fb[5];
	Dictionary res; res["mass_kg"] = mass_kg; res["com_offset"] = com_off; res["inertia"] = inertia; res["inertia_vec"] = inertia_vec; res["face_bounds"] = face_bounds;
	return res;
}

Dictionary VoxelBody3D::evaluate_ground_balance_v3(Basis b, Vector3 he, Dictionary phys_data) {
	Vector3 com_world = cyd_b_mul(b, (Vector3)phys_data["com_offset"]), local_down = cyd_b_inv(b, Vector3(0, -1, 0)).normalized();
	float ax = std::fabs(local_down.x), ay = std::fabs(local_down.y), az = std::fabs(local_down.z);
	Vector3i down_face = (ay >= ax && ay >= az) ? Vector3i(0, (local_down.y < 0.0f) ? -1 : 1, 0) : ((ax >= ay && ax >= az) ? Vector3i((local_down.x < 0.0f) ? -1 : 1, 0, 0) : Vector3i(0, 0, (local_down.z < 0.0f) ? -1 : 1));
	Dictionary face_bounds = phys_data["face_bounds"]; Vector4 bounds = face_bounds.has(down_face) ? (Vector4)face_bounds[down_face] : Vector4(-he.x, he.x, -he.z, he.z);
	Vector3 corners[4];
	if (down_face.y != 0) { float ly = down_face.y * he.y; corners[0] = Vector3(bounds.x, ly, bounds.z); corners[1] = Vector3(bounds.y, ly, bounds.z); corners[2] = Vector3(bounds.x, ly, bounds.w); corners[3] = Vector3(bounds.y, ly, bounds.w); }
	else if (down_face.x != 0) { float lx = down_face.x * he.x; corners[0] = Vector3(lx, bounds.x, bounds.z); corners[1] = Vector3(lx, bounds.y, bounds.z); corners[2] = Vector3(lx, bounds.x, bounds.w); corners[3] = Vector3(lx, bounds.y, bounds.w); }
	else { float lz = down_face.z * he.z; corners[0] = Vector3(bounds.x, bounds.z, lz); corners[1] = Vector3(bounds.y, bounds.z, lz); corners[2] = Vector3(bounds.x, bounds.w, lz); corners[3] = Vector3(bounds.y, bounds.w, lz); }
	float s_min_x = 99999.0f, s_max_x = -99999.0f, s_min_z = 99999.0f, s_max_z = -99999.0f;
	for (int i = 0; i < 4; ++i) { Vector3 wc = cyd_b_mul(b, corners[i]); if (wc.x < s_min_x) s_min_x = wc.x; if (wc.x > s_max_x) s_max_x = wc.x; if (wc.z < s_min_z) s_min_z = wc.z; if (wc.z > s_max_z) s_max_z = wc.z; }
	s_min_x += 0.008f; s_max_x -= 0.008f; s_min_z += 0.008f; s_max_z -= 0.008f;
	if (s_min_x > s_max_x) { float mx = (s_min_x + s_max_x) * 0.5f; s_min_x = mx; s_max_x = mx; }
	if (s_min_z > s_max_z) { float mz = (s_min_z + s_max_z) * 0.5f; s_min_z = mz; s_max_z = mz; }
	float ov_x = (com_world.x > s_max_x) ? (com_world.x - s_max_x) : ((com_world.x < s_min_x) ? (com_world.x - s_min_x) : 0.0f);
	float ov_z = (com_world.z > s_max_z) ? (com_world.z - s_max_z) : ((com_world.z < s_min_z) ? (com_world.z - s_min_z) : 0.0f);
	float eff_hy = MAX(0.042f, std::fabs(b.rows[1].x)*he.x + std::fabs(b.rows[1].y)*he.y + std::fabs(b.rows[1].z)*he.z), com_h = MAX(0.04f, eff_hy + com_world.y);
	bool unbalanced = (std::fabs(ov_x) > 0.004f) || (std::fabs(ov_z) > 0.004f);
	Vector3 ang_acc(0, 0, 0), lin_push(0, 0, 0);
	if (unbalanced) { float t_scale = (15.0f / MAX(0.05f, eff_hy)) * (1.15f + com_h * 2.2f); ang_acc.x = ov_z * t_scale; ang_acc.z = -ov_x * t_scale; lin_push.x = ov_x * 3.8f; lin_push.z = ov_z * 3.8f; }
	Dictionary res; res["is_unbalanced"] = unbalanced; res["ang_accel"] = ang_acc; res["lin_push"] = lin_push; res["com_world"] = com_world;
	return res;
}

Dictionary VoxelBody3D::evaluate_support_points_balance_v3(Vector3 piv_pos, Basis piv_basis, Vector3 com_local, float mass_kg, PackedVector3Array support_pts) {
	int n = support_pts.size();
	Vector3 com_world = piv_pos + cyd_b_mul(piv_basis, com_local);
	bool is_unbalanced = false;
	Vector3 torque_world(0, 0, 0), pivot_pt = com_world, hinge_slip(0, 0, 0), sup_normal(0, 1, 0);
	float min_edge_margin = 0.0f;

	if (n == 1) {
		Vector3 p0 = support_pts[0];
		pivot_pt = p0;
		Vector3 r = com_world - p0;
		Vector3 horiz_r(r.x, 0.0f, r.z);
		if (horiz_r.length() > 0.002f) {
			is_unbalanced = true;
			torque_world = r.cross(Vector3(0.0f, -mass_kg * 15.0f, 0.0f));
			hinge_slip = horiz_r.normalized() * CLAMP(horiz_r.length() * 6.5f, 0.06f, 1.3f);
			min_edge_margin = -horiz_r.length();
		}
	} else if (n >= 2) {
		std::vector<Vector3> pts(n);
		for (int i = 0; i < n; ++i) pts[i] = support_pts[i];
		for (int i = 1; i < n; ++i) {
			Vector3 key = pts[i];
			int j = i - 1;
			while (j >= 0 && (pts[j].x > key.x + 1e-5f || (std::fabs(pts[j].x - key.x) <= 1e-5f && pts[j].z > key.z))) {
				pts[j + 1] = pts[j];
				j--;
			}
			pts[j + 1] = key;
		}
		auto cross2 = [](const Vector3& o, const Vector3& a, const Vector3& b) -> float {
			return (a.x - o.x) * (b.z - o.z) - (a.z - o.z) * (b.x - o.x);
		};
		std::vector<Vector3> hull;
		hull.reserve(n + 1);
		for (int i = 0; i < n; ++i) {
			while (hull.size() >= 2 && cross2(hull[hull.size() - 2], hull[hull.size() - 1], pts[i]) <= 1e-6f) hull.pop_back();
			hull.push_back(pts[i]);
		}
		size_t lower_sz = hull.size();
		for (int i = n - 2; i >= 0; --i) {
			while (hull.size() > lower_sz && cross2(hull[hull.size() - 2], hull[hull.size() - 1], pts[i]) <= 1e-6f) hull.pop_back();
			hull.push_back(pts[i]);
		}
		if (hull.size() > 1) hull.pop_back();

		int m = (int)hull.size();
		float poly_area2 = 0.0f;
		if (m >= 3) {
			for (int i = 1; i < m - 1; ++i) poly_area2 += cross2(hull[0], hull[i], hull[i + 1]);
		}
		if (m <= 2 || std::fabs(poly_area2) < 2e-5f) {
			Vector3 a = pts[0], b_pt = pts[n - 1];
			float best_d2 = -1.0f;
			for (int i = 0; i < m; ++i) {
				for (int j = i + 1; j < m; ++j) {
					float dx = hull[j].x - hull[i].x, dz = hull[j].z - hull[i].z;
					float d2 = dx*dx + dz*dz;
					if (d2 > best_d2) { best_d2 = d2; a = hull[i]; b_pt = hull[j]; }
				}
			}
			float ex = b_pt.x - a.x, ez = b_pt.z - a.z;
			float el2 = ex*ex + ez*ez;
			Vector3 proj = a;
			if (el2 > 1e-6f) {
				float t = CLAMP(((com_world.x - a.x)*ex + (com_world.z - a.z)*ez) / el2, 0.0f, 1.0f);
				proj = a + (b_pt - a) * t;
			}
			pivot_pt = proj;
			Vector3 r = com_world - proj;
			Vector3 horiz_r(r.x, 0.0f, r.z);
			min_edge_margin = -horiz_r.length();
			if (horiz_r.length() > 0.003f) {
				is_unbalanced = true;
				torque_world = r.cross(Vector3(0.0f, -mass_kg * 15.0f, 0.0f));
				hinge_slip = horiz_r.normalized() * CLAMP(horiz_r.length() * 6.5f, 0.06f, 1.3f);
			}
		} else {
			Vector3 centroid(0, 0, 0);
			for (int i = 0; i < m; ++i) centroid += hull[i];
			centroid = centroid * (1.0f / (float)m);

			Vector3 n_acc(0, 0, 0);
			for (int i = 1; i < m - 1; ++i) {
				Vector3 tn = (hull[i] - hull[0]).cross(hull[i + 1] - hull[0]);
				if (tn.y < 0.0f) tn = -tn;
				n_acc += tn;
			}
			if (n_acc.length_squared() > 1e-8f) sup_normal = n_acc.normalized();

			float best_sd = 99999.0f;
			Vector3 best_q = centroid;
			for (int i = 0; i < m; ++i) {
				Vector3 a = hull[i], b_pt = hull[(i + 1) % m];
				float ex = b_pt.x - a.x, ez = b_pt.z - a.z;
				float el = std::sqrt(ex*ex + ez*ez);
				if (el < 1e-5f) continue;
				float nx = -ez / el, nz = ex / el;
				if (nx * (centroid.x - a.x) + nz * (centroid.z - a.z) < 0.0f) { nx = -nx; nz = -nz; }
				float sd = (com_world.x - a.x) * nx + (com_world.z - a.z) * nz;
				float t = CLAMP(((com_world.x - a.x)*ex + (com_world.z - a.z)*ez) / (el * el), 0.0f, 1.0f);
				Vector3 q = a + (b_pt - a) * t;
				if (sd < best_sd) { best_sd = sd; best_q = q; }
			}
			min_edge_margin = best_sd;
			pivot_pt = best_q;
			if (best_sd < 0.002f) {
				is_unbalanced = true;
				Vector3 r = com_world - best_q;
				Vector3 horiz_r(r.x, 0.0f, r.z);
				torque_world = r.cross(Vector3(0.0f, -mass_kg * 15.0f, 0.0f));
				if (horiz_r.length_squared() > 1e-6f) {
					hinge_slip = horiz_r.normalized() * CLAMP((-best_sd + 0.01f) * 6.0f, 0.08f, 1.35f);
				}
			}
		}
	}

	Dictionary res;
	res["is_unbalanced"] = is_unbalanced;
	res["torque_world"] = torque_world;
	res["pivot_pt"] = pivot_pt;
	res["hinge_slip"] = hinge_slip;
	res["support_normal"] = sup_normal;
	res["support_count"] = n;
	res["edge_margin"] = min_edge_margin;
	res["com_world"] = com_world;
	return res;
}

Dictionary VoxelBody3D::evaluate_real_support_and_balance_v3(Vector3 piv_pos, Basis piv_basis, Vector3 half_ext, float frag_scale, PackedInt32Array local_voxels_packed, Dictionary phys_data) const {
	Vector3 gp = get_world_origin_safe();
	float hr = frag_scale * 0.5f;
	Vector3 v_ext((std::fabs(piv_basis.rows[0].x)+std::fabs(piv_basis.rows[0].y)+std::fabs(piv_basis.rows[0].z))*hr + 0.002f,
	              (std::fabs(piv_basis.rows[1].x)+std::fabs(piv_basis.rows[1].y)+std::fabs(piv_basis.rows[1].z))*hr + 0.002f,
	              (std::fabs(piv_basis.rows[2].x)+std::fabs(piv_basis.rows[2].y)+std::fabs(piv_basis.rows[2].z))*hr + 0.002f);
	const uint8_t* ids_r = voxel_ids.ptr();
	const int32_t* vox_r = local_voxels_packed.ptr();
	int count = local_voxels_packed.size() / 4;

	PackedVector3Array sup_pts;
	auto add_pt = [&](float wx, float wy, float wz) {
		if (sup_pts.size() >= 64) return;
		Vector3 cand(wx, wy, wz);
		for (int k = 0; k < sup_pts.size(); ++k) {
			Vector3 d = sup_pts[k] - cand;
			if (d.x*d.x + d.z*d.z < 0.000049f && std::fabs(d.y) < 0.015f) return;
		}
		sup_pts.push_back(cand);
	};

	const int stride = (count > 220) ? MAX(1, count / 220) : 1;
	for (int i = 0; i < count; i += stride) {
		Vector3 loc_c((vox_r[i*4]+0.5f)*frag_scale - half_ext.x, (vox_r[i*4+1]+0.5f)*frag_scale - half_ext.y, (vox_r[i*4+2]+0.5f)*frag_scale - half_ext.z);
		Vector3 vw = piv_pos + cyd_b_mul(piv_basis, loc_c);
		float bot_y = vw.y - v_ext.y;
		int ly0 = MAX(0, (int)std::floor((bot_y - 0.034f - gp.y) / voxel_scale));
		int ly1 = MIN(size_y - 2, (int)std::floor((bot_y + 0.008f - gp.y) / voxel_scale));
		if (ly0 > ly1) continue;
		float fx0 = vw.x - v_ext.x, fx1 = vw.x + v_ext.x;
		float fz0 = vw.z - v_ext.z, fz1 = vw.z + v_ext.z;
		int lx0 = MAX(0, (int)std::floor((fx0 - gp.x) / voxel_scale));
		int lx1 = MIN(size_x - 1, (int)std::floor((fx1 - gp.x) / voxel_scale));
		int lz0 = MAX(0, (int)std::floor((fz0 - gp.z) / voxel_scale));
		int lz1 = MIN(size_z - 1, (int)std::floor((fz1 - gp.z) / voxel_scale));
		for (int lzt = lz0; lzt <= lz1; ++lzt) {
			float wz0 = gp.z + lzt * voxel_scale, wz1 = wz0 + voxel_scale;
			float iz0 = MAX(fz0, wz0), iz1 = MIN(fz1, wz1);
			if (iz1 - iz0 <= 0.003f) continue;
			for (int lxt = lx0; lxt <= lx1; ++lxt) {
				float wx0 = gp.x + lxt * voxel_scale, wx1 = wx0 + voxel_scale;
				float ix0 = MAX(fx0, wx0), ix1 = MIN(fx1, wx1);
				if (ix1 - ix0 <= 0.003f) continue;
				for (int lyt = ly1; lyt >= ly0; --lyt) {
					uint8_t sp_id = ids_r[get_index(lxt, lyt, lzt)];
					bool solid_s = is_solid_voxel_fast(ids_r, lxt, lyt, lzt) && !(count >= 200 && sp_id == 35);
					uint8_t up_id = ids_r[get_index(lxt, lyt + 1, lzt)];
					bool air_above = !is_solid_voxel_fast(ids_r, lxt, lyt + 1, lzt) || (count >= 200 && up_id == 35);
					if (solid_s && air_above) {
						float top_y = gp.y + (lyt + 1) * voxel_scale;
						if (std::fabs(bot_y - top_y) <= 0.036f) {
							float pad_x = MIN(0.002f, (ix1 - ix0) * 0.25f);
							float pad_z = MIN(0.002f, (iz1 - iz0) * 0.25f);
							add_pt(ix0 + pad_x, top_y, iz0 + pad_z);
							add_pt(ix1 - pad_x, top_y, iz0 + pad_z);
							add_pt(ix0 + pad_x, top_y, iz1 - pad_z);
							add_pt(ix1 - pad_x, top_y, iz1 - pad_z);
							break;
						}
					}
				}
			}
		}
	}

	Vector3 com_local = phys_data.has("com_offset") ? (Vector3)phys_data["com_offset"] : Vector3(0, 0, 0);
	float mass_kg = phys_data.has("mass_kg") ? (float)phys_data["mass_kg"] : 1.0f;
	Dictionary res = evaluate_support_points_balance_v3(piv_pos, piv_basis, com_local, mass_kg, sup_pts);
	res["support_pts"] = sup_pts;
	return res;
}

Dictionary VoxelBody3D::mine_crater_v3(Vector3 world_hit_pos, int radius_lim, int radius_sq, float base_damage, int max_destroy_voxels, bool allow_tree_core, bool defer_rebuild) {
	wake_up(); Vector3 gp = get_world_origin_safe();
	int cx = (int)std::floor((world_hit_pos.x - gp.x) / voxel_scale), cy = (int)std::floor((world_hit_pos.y - gp.y) / voxel_scale), cz = (int)std::floor((world_hit_pos.z - gp.z) / voxel_scale);
	uint8_t* ids_w = voxel_ids.ptrw(); int32_t* dur_w = voxel_durability.ptrw();
	const int r_box = CLAMP(radius_lim, 0, 4);
	const int side = r_box * 2 + 1;
	bool pre_exposed[729];
	const int dx6_p[6] = {1,-1,0,0,0,0}, dy6_p[6] = {0,0,1,-1,0,0}, dz6_p[6] = {0,0,0,0,1,-1};
	for (int dz = -r_box; dz <= r_box; ++dz) {
		for (int dy = -r_box; dy <= r_box; ++dy) {
			for (int dx = -r_box; dx <= r_box; ++dx) {
				int bi = (dx + r_box) + side * ((dy + r_box) + side * (dz + r_box));
				int vx = cx + dx, vy = cy + dy, vz = cz + dz;
				bool exp_air = false;
				if (is_valid_coord(vx, vy, vz) && ids_w[get_index(vx, vy, vz)] != 0) {
					for (int d = 0; d < 6; ++d) {
						int nx = vx + dx6_p[d], ny = vy + dy6_p[d], nz = vz + dz6_p[d];
						if (!is_valid_coord(nx, ny, nz)) { exp_air = true; break; }
						uint8_t np = ids_w[get_index(nx, ny, nz)];
						if (np == 0 || np == 52 || np == 54 || np == 55) { exp_air = true; break; }
					}
				}
				pre_exposed[bi] = exp_air;
			}
		}
	}
	PackedInt32Array destroyed_voxels; std::vector<int> destroyed_indices;
	int min_dest_y = 999999, contact_pid = 1, core_hits = 0; bool any_solid = false;
	for (int dz = -r_box; dz <= r_box; ++dz) {
		for (int dy = -r_box; dy <= r_box; ++dy) {
			for (int dx = -r_box; dx <= r_box; ++dx) {
				int d2 = dx*dx + dy*dy + dz*dz; if (d2 > radius_sq) continue;
				int vx = cx + dx, vy = cy + dy, vz = cz + dz;
				if (vx < 0 || vx >= size_x || vy < 3 || vy >= size_y || vz < 0 || vz >= size_z) continue;
				int idx = get_index(vx, vy, vz); uint8_t pid = ids_w[idx]; if (pid == 0) continue;
				any_solid = true; contact_pid = pid;
				int bi = (dx + r_box) + side * ((dy + r_box) + side * (dz + r_box));
				if ((pid == 33 || pid == 34 || pid == 36) && !pre_exposed[bi]) {
					continue;
				}
				if (cyd_is_bedrock_or_core(pid)) {
					if (!(allow_tree_core && pid == 33 && core_hits < 4)) continue;
				}
				float atten = (d2 <= 1) ? 1.0f : ((d2 <= 3) ? 0.68f : 0.38f);
				float ak = (pid == 33) ? 24.0f : ((pid == 34 || pid == 36) ? 18.0f : ((pid == 1 || pid == 51 || pid == 7) ? 14.0f : 4.0f));
				float net = base_damage * atten - ak; if (net <= 0.0f) continue;
				dur_w[idx] -= (int32_t)std::round(net);
				if (dur_w[idx] <= 0) {
					if (pid == 33) core_hits++;
					destroyed_voxels.push_back(chunk_gx_origin + vx); destroyed_voxels.push_back(vy); destroyed_voxels.push_back(chunk_gz_origin + vz); destroyed_voxels.push_back(pid);
					destroyed_indices.push_back(idx); ids_w[idx] = 0; dur_w[idx] = 0;
					if (vy < min_dest_y) min_dest_y = vy;
					if (vy < min_mined_y) min_mined_y = vy;
					if ((int)destroyed_indices.size() >= max_destroy_voxels) break;
				}
			}
			if ((int)destroyed_indices.size() >= max_destroy_voxels) break;
		}
		if ((int)destroyed_indices.size() >= max_destroy_voxels) break;
	}
	Array floating_clusters;
	if (!destroyed_indices.empty()) {
		for (size_t i = 0; i < destroyed_indices.size(); ++i) {
			int idx = destroyed_indices[i]; uint8_t pid = (uint8_t)destroyed_voxels[i * 4 + 3];
			int vx = idx % size_x, vy = (idx / size_x) % size_y, vz = idx / (size_x * size_y);
			if ((pid == 1 || pid == 51 || pid == 7) && vy >= 2) {
				int b_idx = get_index(vx, vy - 1, vz);
				if (ids_w[b_idx] == 0) { ids_w[b_idx] = 17; dur_w[b_idx] = PixelDatabase::get_pixel_fast(17).max_durability; }
			}
		}
		int total = size_x * size_y * size_z;
		if ((int)s_bfs_stamp.size() < total) s_bfs_stamp.assign(total, 0);
		if ((int)s_bfs_anchored_stamp.size() < total) s_bfs_anchored_stamp.assign(total, 0);
		s_bfs_cur_id++; int pass_anchor_mark = s_bfs_cur_id;
		const int dx6[6] = {1,-1,0,0,0,0}, dy6[6] = {0,0,1,-1,0,0}, dz6[6] = {0,0,0,0,1,-1};
		std::vector<int> seeds; s_bfs_cur_id++; int seed_mark = s_bfs_cur_id;
		for (size_t i = 0; i < destroyed_indices.size(); ++i) {
			int idx = destroyed_indices[i], vx = idx % size_x, vy = (idx / size_x) % size_y, vz = idx / (size_x * size_y);
			for (int d = 0; d < 6; ++d) {
				if (dy6[d] < 0) continue;
				int nx = vx + dx6[d], ny = vy + dy6[d], nz = vz + dz6[d];
				if (!is_valid_coord(nx, ny, nz) || ny < min_dest_y) continue;
				int ni = get_index(nx, ny, nz); uint8_t npid = ids_w[ni];
				if (npid == 0 || cyd_is_bedrock_or_core(npid)) continue;
				if ((npid == 52 || npid == 54 || npid == 55) && ny >= 1 && ids_w[get_index(nx, ny - 1, nz)] == 0) { ids_w[ni] = 0; dur_w[ni] = 0; continue; }
				if (s_bfs_stamp[ni] != seed_mark) { s_bfs_stamp[ni] = seed_mark; seeds.push_back(ni); }
			}
		}
		int checked_seeds = 0;
		for (size_t s = 0; s < seeds.size() && checked_seeds < 20; ++s) {
			int start_idx = seeds[s]; uint8_t spid = ids_w[start_idx];
			if (spid == 0 || cyd_is_bedrock_or_core(spid) || s_bfs_anchored_stamp[start_idx] == pass_anchor_mark) continue;
			checked_seeds++; s_bfs_cur_id++; int cur_mark = s_bfs_cur_id;
			std::vector<int> comp; comp.reserve(68); std::queue<int> q; q.push(start_idx); s_bfs_stamp[start_idx] = cur_mark;
			bool anchored = false;
			while (!q.empty()) {
				int c = q.front(); q.pop();
				if (s_bfs_anchored_stamp[c] == pass_anchor_mark) { anchored = true; break; }
				int vx = c % size_x, vy = (c / size_x) % size_y, vz = c / (size_x * size_y); uint8_t cpid = ids_w[c];
				if (cpid == 0) continue;
				if (vy < min_dest_y || vy <= 6 || vx == 0 || vx == size_x - 1 || vz == 0 || vz == size_z - 1 || cyd_is_bedrock_or_core(cpid)) { anchored = true; break; }
				comp.push_back(c); if ((int)comp.size() > 64) { anchored = true; break; }
				for (int d = 0; d < 6; ++d) {
					int nx = vx + dx6[d], ny = vy + dy6[d], nz = vz + dz6[d]; if (!is_valid_coord(nx, ny, nz)) continue;
					int ni = get_index(nx, ny, nz); if (s_bfs_stamp[ni] == cur_mark) continue;
					uint8_t npid = ids_w[ni];
					if (npid != 0) {
						if (s_bfs_anchored_stamp[ni] == pass_anchor_mark || ny < min_dest_y || cyd_is_bedrock_or_core(npid)) { anchored = true; break; }
						s_bfs_stamp[ni] = cur_mark; q.push(ni);
					}
				}
				if (anchored) break;
			}
			if (anchored) { for (size_t k = 0; k < comp.size(); ++k) s_bfs_anchored_stamp[comp[k]] = pass_anchor_mark; }
			else if (!comp.empty()) {
				PackedInt32Array c_packed;
				for (size_t k = 0; k < comp.size(); ++k) {
					int idx = comp[k], vx = idx % size_x, vy = (idx / size_x) % size_y, vz = idx / (size_x * size_y);
					c_packed.push_back(chunk_gx_origin + vx); c_packed.push_back(vy); c_packed.push_back(chunk_gz_origin + vz); c_packed.push_back(ids_w[idx]);
					ids_w[idx] = 0; dur_w[idx] = 0; if (vy < min_mined_y) min_mined_y = vy;
				}
				floating_clusters.push_back(c_packed);
			}
		}
		if (!defer_rebuild) rebuild_mesh();
	}
	Dictionary res; res["any_solid"] = any_solid; res["contact_pid"] = contact_pid; res["destroyed_voxels"] = destroyed_voxels; res["floating_clusters"] = floating_clusters; res["dirty_mesh"] = !destroyed_indices.empty();
	return res;
}

Dictionary VoxelBody3D::evaluate_and_extract_tree_collapse_v3(Vector3 world_hit_pos) {
	Dictionary res;
	res["collapsed"] = false;
	res["snapped_by_weight"] = false;
	res["touches_border"] = false;
	wake_up();
	Vector3 gp = get_world_origin_safe();
	int cx = (int)std::floor((world_hit_pos.x - gp.x) / voxel_scale);
	int cy = (int)std::floor((world_hit_pos.y - gp.y) / voxel_scale);
	int cz = (int)std::floor((world_hit_pos.z - gp.z) / voxel_scale);
	uint8_t* ids_w = voxel_ids.ptrw();
	int32_t* dur_w = voxel_durability.ptrw();

	auto is_wood = [](uint8_t p) -> bool { return (p == 33 || p == 34 || p == 36); };
	auto is_tree_mat = [](uint8_t p) -> bool { return (p == 33 || p == 34 || p == 35 || p == 36 || p == 37 || p == 38); };

	// Keresünk faanyag-magokat a vágási pont felett (amiből kiderül, van-e még felfelé törzs/korona)
	std::vector<int> upper_seeds;
	for (int dy = 1; dy <= 7; ++dy) {
		int vy = cy + dy;
		if (vy < 3 || vy >= size_y) continue;
		for (int dz = -6; dz <= 6; ++dz) {
			int vz = cz + dz;
			if (vz < 0 || vz >= size_z) continue;
			for (int dx = -6; dx <= 6; ++dx) {
				int vx = cx + dx;
				if (vx < 0 || vx >= size_x) continue;
				int idx = get_index(vx, vy, vz);
				if (ids_w[idx] == 33 || ids_w[idx] == 34) upper_seeds.push_back(idx);
			}
		}
		if (!upper_seeds.empty()) break;
	}
	if (upper_seeds.empty()) return res;

	int x0 = MAX(0, cx - 32), x1 = MIN(size_x - 1, cx + 32);
	int z0 = MAX(0, cz - 32), z1 = MIN(size_z - 1, cz + 32);
	int y0 = 1, y1 = MIN(size_y - 1, cy + 92);

	int total = size_x * size_y * size_z;
	if ((int)s_bfs_stamp.size() < total) s_bfs_stamp.assign(total, 0);
	s_bfs_cur_id++;
	int wood_mark = s_bfs_cur_id;

	std::queue<int> q;
	for (int s_idx : upper_seeds) {
		if (s_bfs_stamp[s_idx] != wood_mark) {
			s_bfs_stamp[s_idx] = wood_mark;
			q.push(s_idx);
		}
	}

	const int dx6[6] = {1,-1,0,0,0,0}, dy6[6] = {0,0,1,-1,0,0}, dz6[6] = {0,0,0,0,1,-1};
	const int sl_min_y = MAX(2, cy - 6), sl_max_y = MIN(size_y - 2, cy + 6);
	const int sl_count = sl_max_y - sl_min_y + 1;
	std::vector<int> sl_core(sl_count, 0), sl_bark(sl_count, 0);
	std::vector<double> sl_sx(sl_count, 0.0), sl_sz(sl_count, 0.0);
	std::vector<std::vector<int>> sl_vox(sl_count);

	bool touches_ground = false;
	int upper_wood_n = 0;
	double up_com_x = 0.0, up_com_z = 0.0;

	while (!q.empty()) {
		int c = q.front(); q.pop();
		int vx = c % size_x, vy = (c / size_x) % size_y, vz = c / (size_x * size_y);
		uint8_t p = ids_w[c];
		if (vy <= 4) touches_ground = true;
		if (vy >= cy + 2) {
			upper_wood_n++;
			up_com_x += vx;
			up_com_z += vz;
		}
		if (vy >= sl_min_y && vy <= sl_max_y && abs(vx - cx) <= 10 && abs(vz - cz) <= 10) {
			int si = vy - sl_min_y;
			if (p == 33) sl_core[si]++;
			else sl_bark[si]++;
			sl_sx[si] += vx; sl_sz[si] += vz;
			sl_vox[si].push_back(c);
		}
		if (vy >= 1) {
			uint8_t bp = ids_w[get_index(vx, vy - 1, vz)];
			if (bp != 0 && !is_tree_mat(bp) && bp != 52 && bp != 54 && bp != 55) touches_ground = true;
		}
		for (int d = 0; d < 6; ++d) {
			int nx = vx + dx6[d], ny = vy + dy6[d], nz = vz + dz6[d];
			if (nx < x0 || nx > x1 || ny < y0 || ny > y1 || nz < z0 || nz > z1) continue;
			int ni = get_index(nx, ny, nz);
			if (s_bfs_stamp[ni] == wood_mark) continue;
			if (is_wood(ids_w[ni])) {
				s_bfs_stamp[ni] = wood_mark;
				q.push(ni);
			}
		}
	}

	if (upper_wood_n < 12) return res;
	up_com_x /= (double)upper_wood_n;
	up_com_z /= (double)upper_wood_n;

	bool collapsed = false;
	bool snapped_by_weight = false;
	int cut_y = cy;
	double neck_cx = cx, neck_cz = cz;
	PackedInt32Array snapped_voxels;

	if (!touches_ground) {
		collapsed = true;
	} else {
		float min_cap = 999999.0f;
		int best_si = -1;
		for (int si = 0; si < sl_count; ++si) {
			int tot_sl = sl_core[si] + sl_bark[si];
			if (tot_sl <= 0) continue;
			float cap = (float)sl_core[si] * 1.0f + (float)sl_bark[si] * 0.38f;
			if (cap < min_cap) {
				min_cap = cap;
				best_si = si;
			}
		}
		if (best_si >= 0) {
			int tot_b = sl_core[best_si] + sl_bark[best_si];
			neck_cx = sl_sx[best_si] / (double)tot_b;
			neck_cz = sl_sz[best_si] / (double)tot_b;
			float ecc = (float)std::sqrt((up_com_x - neck_cx)*(up_com_x - neck_cx) + (up_com_z - neck_cz)*(up_com_z - neck_cz));
			float load_req = MAX(13.0f, (float)upper_wood_n * 0.015f) * (1.0f + ecc * 0.14f);
			if (min_cap < load_req && min_cap < 28.0f) {
				collapsed = true;
				snapped_by_weight = true;
				cut_y = sl_min_y + best_si;
				for (int s_idx : sl_vox[best_si]) {
					int vx = s_idx % size_x, vy = (s_idx / size_x) % size_y, vz = s_idx / (size_x * size_y);
					snapped_voxels.push_back(chunk_gx_origin + vx);
					snapped_voxels.push_back(vy);
					snapped_voxels.push_back(chunk_gz_origin + vz);
					snapped_voxels.push_back(ids_w[s_idx]);
					ids_w[s_idx] = 0; dur_w[s_idx] = 0;
				}
			}
		}
	}

	if (!collapsed) return res;

	// Kivágott vagy elroppant teljes felső faanyag + lombkorona összegyűjtése
	s_bfs_cur_id++;
	int ext_mark = s_bfs_cur_id;
	std::queue<int> eq;
	int min_ext_y = snapped_by_weight ? (cut_y + 1) : MAX(2, cy - 8);
	for (int s_idx : upper_seeds) {
		int vy = (s_idx / size_x) % size_y;
		if (vy >= min_ext_y && ids_w[s_idx] != 0) {
			s_bfs_stamp[s_idx] = ext_mark;
			eq.push(s_idx);
		}
	}
	if (eq.empty()) {
		for (int dy = 1; dy <= 10; ++dy) {
			int vy = cut_y + dy;
			if (vy >= size_y) break;
			for (int dz = -8; dz <= 8; ++dz) {
				int vz = cz + dz; if (vz < 0 || vz >= size_z) continue;
				for (int dx = -8; dx <= 8; ++dx) {
					int vx = cx + dx; if (vx < 0 || vx >= size_x) continue;
					int idx = get_index(vx, vy, vz);
					if (is_tree_mat(ids_w[idx]) && s_bfs_stamp[idx] != ext_mark) {
						s_bfs_stamp[idx] = ext_mark; eq.push(idx);
					}
				}
			}
			if (!eq.empty()) break;
		}
	}

	PackedInt32Array tree_voxels;
	bool touches_border = false;
	int bx_min = size_x, bx_max = -1, by_min = size_y, by_max = -1, bz_min = size_z, bz_max = -1;
	while (!eq.empty()) {
		int c = eq.front(); eq.pop();
		int vx = c % size_x, vy = (c / size_x) % size_y, vz = c / (size_x * size_y);
		uint8_t p = ids_w[c];
		if (!is_tree_mat(p)) continue;
		if (vx == 0 || vx == size_x - 1 || vz == 0 || vz == size_z - 1) touches_border = true;
		if (vx < bx_min) bx_min = vx;
		if (vx > bx_max) bx_max = vx;
		if (vy < by_min) by_min = vy;
		if (vy > by_max) by_max = vy;
		if (vz < bz_min) bz_min = vz;
		if (vz > bz_max) bz_max = vz;
		tree_voxels.push_back(chunk_gx_origin + vx);
		tree_voxels.push_back(vy);
		tree_voxels.push_back(chunk_gz_origin + vz);
		tree_voxels.push_back((int)p);
		ids_w[c] = 0; dur_w[c] = 0;
		if (vy < min_mined_y) min_mined_y = vy;

		for (int d = 0; d < 6; ++d) {
			int nx = vx + dx6[d], ny = vy + dy6[d], nz = vz + dz6[d];
			if (nx < 0 || nx >= size_x || ny < min_ext_y || ny >= size_y || nz < 0 || nz >= size_z) continue;
			int ni = get_index(nx, ny, nz);
			if (s_bfs_stamp[ni] == ext_mark) continue;
			if (is_tree_mat(ids_w[ni])) {
				s_bfs_stamp[ni] = ext_mark;
				eq.push(ni);
			}
		}
	}

	if (tree_voxels.size() <= 0) return res;
	Vector3 fall_dir((float)(up_com_x - neck_cx), 0.0f, (float)(up_com_z - neck_cz));
	if (fall_dir.length_squared() < 0.04f) {
		fall_dir = Vector3((float)(neck_cx - cx), 0.0f, (float)(neck_cz - cz));
	}
	if (fall_dir.length_squared() < 0.04f) fall_dir = Vector3(1.0f, 0.0f, 0.35f);
	fall_dir.y = 0.0f;
	fall_dir.normalize();

	res["collapsed"] = true;
	res["snapped_by_weight"] = snapped_by_weight;
	res["snapped_voxels"] = snapped_voxels;
	res["tree_voxels"] = tree_voxels;
	res["fall_dir"] = fall_dir;
	res["touches_border"] = touches_border;
	res["min_gpos"] = Vector3i(chunk_gx_origin + bx_min, by_min, chunk_gz_origin + bz_min);
	res["max_gpos"] = Vector3i(chunk_gx_origin + bx_max, by_max, chunk_gz_origin + bz_max);
	res["cut_gy"] = cut_y;
	return res;
}

Dictionary VoxelBody3D::evaluate_structure_stress_v3(Vector3 world_hit_pos, int mode_hint) {
	Dictionary res;
	res["overloaded"] = false;
	res["touches_ground"] = true;
	res["is_tree"] = false;
	res["material_class"] = String("stone");
	res["cut_gy"] = 0;
	res["cut_normal"] = Vector3(0.0f, 1.0f, 0.0f);
	res["neck_center"] = world_hit_pos;
	res["fall_dir"] = Vector3(1.0f, 0.0f, 0.35f).normalized();
	res["min_cap"] = 9999.0f;
	res["load_req"] = 0.0f;
	res["slice_voxels"] = PackedInt32Array();
	res["upper_voxel_count"] = 0;

	wake_up();
	Vector3 gp = get_world_origin_safe();
	int cx = (int)std::floor((world_hit_pos.x - gp.x) / voxel_scale);
	int cy = (int)std::floor((world_hit_pos.y - gp.y) / voxel_scale);
	int cz = (int)std::floor((world_hit_pos.z - gp.z) / voxel_scale);
	const uint8_t* ids_r = voxel_ids.ptr();
	if (!ids_r) return res;

	auto is_wood = [](uint8_t p) -> bool { return (p == 33 || p == 34 || p == 36); };
	auto is_tree_mat = [](uint8_t p) -> bool { return (p == 33 || p == 34 || p == 35 || p == 36 || p == 37 || p == 38); };
	auto is_soil_mat = [](uint8_t p) -> bool { return (p == 1 || p == 7 || p == 51 || p == 37 || p == 38); };
	auto is_solid_gen = [](uint8_t p) -> bool { return (p != 0 && p != 52 && p != 54 && p != 55); };
	auto mat_cap_weight = [&](uint8_t p) -> float {
		if (p == 33) return 1.0f;
		if (p == 34 || p == 36) return 0.38f;
		if (p == 35) return 0.12f;
		if (is_soil_mat(p)) return 0.45f;
		if (p >= 24 && p <= 31) return 2.15f;
		if (p == 8 || p == 17 || (p >= 19 && p <= 21) || p == 56) return 1.45f;
		return 0.90f;
	};
	auto mat_mass_weight = [&](uint8_t p) -> float {
		if (p == 35) return 0.15f;
		if (is_soil_mat(p)) return 0.65f;
		if (p == 33 || p == 34 || p == 36) return 0.95f;
		if (p >= 24 && p <= 31) return 2.40f;
		return 1.55f;
	};

	bool is_tree = (mode_hint == 1);
	if (mode_hint == 0) {
		int tree_hits = 0, solid_hits = 0;
		for (int dy = 0; dy <= 5; ++dy) {
			int vy = cy + dy; if (vy < 2 || vy >= size_y) continue;
			for (int dz = -3; dz <= 3; ++dz) {
				int vz = cz + dz; if (vz < 0 || vz >= size_z) continue;
				for (int dx = -3; dx <= 3; ++dx) {
					int vx = cx + dx; if (vx < 0 || vx >= size_x) continue;
					uint8_t p = ids_r[get_index(vx, vy, vz)];
					if (is_wood(p)) tree_hits++;
					else if (is_solid_gen(p) && !is_tree_mat(p)) solid_hits++;
				}
			}
		}
		is_tree = (tree_hits > 0 && tree_hits >= solid_hits / 3);
	}

	const int dx6[6] = {1,-1,0,0,0,0}, dy6[6] = {0,0,1,-1,0,0}, dz6[6] = {0,0,0,0,1,-1};
	int total = size_x * size_y * size_z;
	if ((int)s_bfs_stamp.size() < total) s_bfs_stamp.assign(total, 0);

	if (is_tree) {
		std::vector<int> upper_seeds;
		for (int dy = 1; dy <= 7; ++dy) {
			int vy = cy + dy; if (vy < 3 || vy >= size_y) continue;
			for (int dz = -6; dz <= 6; ++dz) {
				int vz = cz + dz; if (vz < 0 || vz >= size_z) continue;
				for (int dx = -6; dx <= 6; ++dx) {
					int vx = cx + dx; if (vx < 0 || vx >= size_x) continue;
					int idx = get_index(vx, vy, vz);
					if (ids_r[idx] == 33 || ids_r[idx] == 34 || ids_r[idx] == 36) upper_seeds.push_back(idx);
				}
			}
			if (!upper_seeds.empty()) break;
		}
		if (upper_seeds.empty()) return res;

		int x0 = MAX(0, cx - 32), x1 = MIN(size_x - 1, cx + 32);
		int z0 = MAX(0, cz - 32), z1 = MIN(size_z - 1, cz + 32);
		int y0 = 1, y1 = MIN(size_y - 1, cy + 92);

		s_bfs_cur_id++; int wood_mark = s_bfs_cur_id;
		std::queue<int> q;
		for (int s_idx : upper_seeds) {
			if (s_bfs_stamp[s_idx] != wood_mark) { s_bfs_stamp[s_idx] = wood_mark; q.push(s_idx); }
		}

		const int sl_min_y = MAX(2, cy - 6), sl_max_y = MIN(size_y - 2, cy + 6);
		const int sl_count = sl_max_y - sl_min_y + 1;
		std::vector<int> sl_core(sl_count, 0), sl_bark(sl_count, 0);
		std::vector<double> sl_sx(sl_count, 0.0), sl_sz(sl_count, 0.0);
		std::vector<std::vector<int>> sl_vox(sl_count);

		bool touches_ground = false;
		int upper_wood_n = 0;
		double up_com_x = 0.0, up_com_z = 0.0;

		while (!q.empty()) {
			int c = q.front(); q.pop();
			int vx = c % size_x, vy = (c / size_x) % size_y, vz = c / (size_x * size_y);
			uint8_t p = ids_r[c];
			if (vy <= 4) touches_ground = true;
			if (vy >= cy + 2) { upper_wood_n++; up_com_x += vx; up_com_z += vz; }
			if (vy >= sl_min_y && vy <= sl_max_y && abs(vx - cx) <= 10 && abs(vz - cz) <= 10) {
				int si = vy - sl_min_y;
				if (p == 33) sl_core[si]++; else sl_bark[si]++;
				sl_sx[si] += vx; sl_sz[si] += vz;
				sl_vox[si].push_back(c);
			}
			if (vy >= 1) {
				uint8_t bp = ids_r[get_index(vx, vy - 1, vz)];
				if (bp != 0 && !is_tree_mat(bp) && bp != 52 && bp != 54 && bp != 55) touches_ground = true;
			}
			for (int d = 0; d < 6; ++d) {
				int nx = vx + dx6[d], ny = vy + dy6[d], nz = vz + dz6[d];
				if (nx < x0 || nx > x1 || ny < y0 || ny > y1 || nz < z0 || nz > z1) continue;
				int ni = get_index(nx, ny, nz);
				if (s_bfs_stamp[ni] == wood_mark) continue;
				if (is_wood(ids_r[ni])) { s_bfs_stamp[ni] = wood_mark; q.push(ni); }
			}
		}

		if (upper_wood_n < 10) return res;
		up_com_x /= (double)upper_wood_n;
		up_com_z /= (double)upper_wood_n;

		float min_cap = 999999.0f;
		int best_si = -1;
		for (int si = 0; si < sl_count; ++si) {
			int tot_sl = sl_core[si] + sl_bark[si];
			if (tot_sl <= 0) continue;
			float cap = (float)sl_core[si] * 1.0f + (float)sl_bark[si] * 0.38f;
			if (cap < min_cap) { min_cap = cap; best_si = si; }
		}

		double neck_cx = cx, neck_cz = cz;
		int cut_y = cy;
		float load_req = MAX(22.0f, (float)upper_wood_n * 0.032f);
		bool overloaded = !touches_ground;

		if (best_si >= 0) {
			int tot_b = sl_core[best_si] + sl_bark[best_si];
			neck_cx = sl_sx[best_si] / (double)tot_b;
			neck_cz = sl_sz[best_si] / (double)tot_b;
			cut_y = sl_min_y + best_si;
			float ecc = (float)std::sqrt((up_com_x - neck_cx)*(up_com_x - neck_cx) + (up_com_z - neck_cz)*(up_com_z - neck_cz));
			load_req = MAX(22.0f, (float)upper_wood_n * 0.032f) * (1.0f + ecc * 0.18f);
			if (min_cap < load_req && min_cap < 36.0f) overloaded = true;
		}

		Vector3 fall_dir((float)(up_com_x - neck_cx), 0.0f, (float)(up_com_z - neck_cz));
		if (fall_dir.length_squared() < 0.04f) fall_dir = Vector3((float)(neck_cx - cx), 0.0f, (float)(neck_cz - cz));
		if (fall_dir.length_squared() < 0.04f) fall_dir = Vector3(1.0f, 0.0f, 0.35f);
		fall_dir.y = 0.0f; fall_dir.normalize();

		PackedInt32Array slice_voxels;
		if (overloaded && touches_ground && best_si >= 0) {
			std::vector<std::pair<float, int>> scored;
			scored.reserve(sl_vox[best_si].size());
			for (int s_idx : sl_vox[best_si]) {
				int vx = s_idx % size_x, vz = s_idx / (size_x * size_y);
				uint8_t p = ids_r[s_idx];
				float sc = ((float)vx - (float)neck_cx) * (-fall_dir.x) + ((float)vz - (float)neck_cz) * (-fall_dir.z);
				if (p == 34 || p == 36) sc += 2.2f;
				scored.push_back({sc, s_idx});
			}
			std::sort(scored.begin(), scored.end(), [](const std::pair<float, int>& a, const std::pair<float, int>& b) { return a.first > b.first; });
			for (const auto& pr : scored) {
				int s_idx = pr.second;
				int vx = s_idx % size_x, vy = (s_idx / size_x) % size_y, vz = s_idx / (size_x * size_y);
				slice_voxels.push_back(chunk_gx_origin + vx);
				slice_voxels.push_back(vy);
				slice_voxels.push_back(chunk_gz_origin + vz);
				slice_voxels.push_back((int)ids_r[s_idx]);
			}
		}

		res["overloaded"] = overloaded;
		res["touches_ground"] = touches_ground;
		res["is_tree"] = true;
		res["material_class"] = String("wood");
		res["cut_gy"] = cut_y;
		res["cut_normal"] = Vector3(0.0f, 1.0f, 0.0f);
		res["neck_center"] = gp + Vector3((float)neck_cx + 0.5f, (float)cut_y + 0.5f, (float)neck_cz + 0.5f) * voxel_scale;
		res["fall_dir"] = fall_dir;
		res["min_cap"] = (best_si >= 0) ? min_cap : 0.0f;
		res["load_req"] = load_req;
		res["slice_voxels"] = slice_voxels;
		res["upper_voxel_count"] = upper_wood_n;
		return res;
	}

	// Altalanos szerkezet-elemzes (ko, fold, oszlop, barlangteto, vizszintes tulnyulas / hid):
	std::vector<int> seeds;
	int soil_cnt = 0, stone_cnt = 0;
	for (int dy = 0; dy <= 5; ++dy) {
		int vy = cy + dy; if (vy < 4 || vy >= size_y) continue;
		for (int dz = -3; dz <= 3; ++dz) {
			int vz = cz + dz; if (vz < 0 || vz >= size_z) continue;
			for (int dx = -3; dx <= 3; ++dx) {
				int vx = cx + dx; if (vx < 0 || vx >= size_x) continue;
				int idx = get_index(vx, vy, vz);
				uint8_t p = ids_r[idx];
				if (is_solid_gen(p) && !is_tree_mat(p)) {
					seeds.push_back(idx);
					if (is_soil_mat(p)) soil_cnt++; else stone_cnt++;
				}
			}
		}
		if (!seeds.empty() && dy >= 1) break;
	}
	if (seeds.empty()) return res;

	const int MAX_STRUCT_BFS = 2600;
	int x0 = MAX(0, cx - 22), x1 = MIN(size_x - 1, cx + 22);
	int z0 = MAX(0, cz - 22), z1 = MIN(size_z - 1, cz + 22);
	int y0 = MAX(1, cy - 4), y1 = MIN(size_y - 1, cy + 44);

	s_bfs_cur_id++; int gen_mark = s_bfs_cur_id;
	std::queue<int> q;
	for (int s_idx : seeds) {
		if (s_bfs_stamp[s_idx] != gen_mark) { s_bfs_stamp[s_idx] = gen_mark; q.push(s_idx); }
	}

	const int sl_min_y = MAX(3, cy - 3), sl_max_y = MIN(size_y - 2, cy + 4);
	const int sl_count = sl_max_y - sl_min_y + 1;
	std::vector<float> sl_cap(sl_count, 0.0f);
	std::vector<double> sl_sx(sl_count, 0.0), sl_sz(sl_count, 0.0);
	std::vector<int> sl_cnt(sl_count, 0);
	std::vector<std::vector<int>> sl_vox(sl_count);

	bool touches_ground = false;
	bool hit_mass_cap = false;
	int comp_count = 0, upper_count = 0;
	float upper_mass = 0.0f;
	double up_com_x = 0.0, up_com_y = 0.0, up_com_z = 0.0;
	int min_comp_y = size_y;
	double sup_sx = 0.0, sup_sz = 0.0; int sup_cnt = 0;

	std::vector<int> comp_indices;
	comp_indices.reserve(512);

	while (!q.empty()) {
		int c = q.front(); q.pop();
		int vx = c % size_x, vy = (c / size_x) % size_y, vz = c / (size_x * size_y);
		uint8_t p = ids_r[c];
		comp_count++;
		comp_indices.push_back(c);
		if (vy < min_comp_y) min_comp_y = vy;
		if (vy <= 4 || vx == 0 || vx == size_x - 1 || vz == 0 || vz == size_z - 1) touches_ground = true;
		if (vy <= y0) {
			touches_ground = true;
			sup_sx += vx; sup_sz += vz; sup_cnt++;
			continue; // Ne ontsuk el a talaj alatti vegtelen terepet!
		}
		if (comp_count >= MAX_STRUCT_BFS) { touches_ground = true; hit_mass_cap = true; break; }

		if (vy >= cy) {
			float mw = mat_mass_weight(p);
			upper_count++; upper_mass += mw;
			up_com_x += vx * mw; up_com_y += vy * mw; up_com_z += vz * mw;
		}
		if (vy >= sl_min_y && vy <= sl_max_y && abs(vx - cx) <= 8 && abs(vz - cz) <= 8) {
			int si = vy - sl_min_y;
			sl_cap[si] += mat_cap_weight(p);
			sl_sx[si] += vx; sl_sz[si] += vz; sl_cnt[si]++;
			sl_vox[si].push_back(c);
		}
		for (int d = 0; d < 6; ++d) {
			int nx = vx + dx6[d], ny = vy + dy6[d], nz = vz + dz6[d];
			if (nx < x0 || nx > x1 || ny < y0 || ny > y1 || nz < z0 || nz > z1) continue;
			int ni = get_index(nx, ny, nz);
			if (s_bfs_stamp[ni] == gen_mark) continue;
			uint8_t np = ids_r[ni];
			if (is_solid_gen(np) && !is_tree_mat(np)) { s_bfs_stamp[ni] = gen_mark; q.push(ni); }
		}
	}

	if (upper_count < 4) return res;
	if (upper_mass > 0.001f) { up_com_x /= upper_mass; up_com_y /= upper_mass; up_com_z /= upper_mass; }
	String mat_cls = (soil_cnt > stone_cnt) ? String("soil") : String("stone");

	if (!touches_ground && comp_count >= 4 && !hit_mass_cap) {
		Vector3 fdir((float)(up_com_x - cx), 0.0f, (float)(up_com_z - cz));
		if (fdir.length_squared() < 0.04f) fdir = Vector3(1.0f, 0.0f, 0.25f);
		fdir.normalize();
		res["overloaded"] = true;
		res["touches_ground"] = false;
		res["is_tree"] = false;
		res["material_class"] = mat_cls;
		res["cut_gy"] = MAX(2, min_comp_y);
		res["cut_normal"] = Vector3(0.0f, 1.0f, 0.0f);
		res["neck_center"] = gp + Vector3((float)up_com_x + 0.5f, (float)min_comp_y + 0.5f, (float)up_com_z + 0.5f) * voxel_scale;
		res["fall_dir"] = fdir;
		res["min_cap"] = 0.0f;
		res["load_req"] = MAX(5.0f, upper_mass * 0.025f);
		res["upper_voxel_count"] = upper_count;
		return res;
	}

	if (hit_mass_cap || upper_count < 10) return res;

	// 1) Fuggoleges nyak / oszlop terheles ellenorzese:
	float min_cap = 999999.0f;
	int best_si = -1;
	for (int si = 0; si < sl_count; ++si) {
		if (sl_cnt[si] <= 0) continue;
		if (sl_cap[si] < min_cap) { min_cap = sl_cap[si]; best_si = si; }
	}
	bool overloaded = false;
	int cut_y = cy;
	Vector3 cut_normal(0.0f, 1.0f, 0.0f);
	double neck_cx = cx, neck_cz = cz;
	float load_req = 0.0f;
	std::vector<int> chosen_slice;

	if (best_si >= 0) {
		neck_cx = sl_sx[best_si] / (double)sl_cnt[best_si];
		neck_cz = sl_sz[best_si] / (double)sl_cnt[best_si];
		float ecc = (float)std::sqrt((up_com_x - neck_cx)*(up_com_x - neck_cx) + (up_com_z - neck_cz)*(up_com_z - neck_cz));
		load_req = MAX(5.5f, upper_mass * 0.024f) * (1.0f + ecc * 0.16f);
		if (min_cap < load_req && min_cap < 24.0f) {
			overloaded = true;
			cut_y = sl_min_y + best_si;
			chosen_slice = sl_vox[best_si];
		}
	}

	// 2) Vizszintes tulnyulas / hid / erkely hajlitas-nyiras ellenorzese:
	if (!overloaded && sup_cnt > 0) {
		double scx = sup_sx / (double)sup_cnt, scz = sup_sz / (double)sup_cnt;
		double cdx = up_com_x - scx, cdz = up_com_z - scz;
		float cant_dist = (float)std::sqrt(cdx * cdx + cdz * cdz);
		if (cant_dist >= 3.0f) {
			bool along_x = (std::abs(cdx) >= std::abs(cdz));
			int dir_sign = along_x ? (cdx >= 0.0 ? 1 : -1) : (cdz >= 0.0 ? 1 : -1);
			float h_cap = 0.0f;
			std::vector<int> h_vox;
			int plane_coord = along_x ? cx : cz;
			for (int idx : comp_indices) {
				int vx = idx % size_x, vy = (idx / size_x) % size_y, vz = idx / (size_x * size_y);
				int coord = along_x ? vx : vz;
				if (coord == plane_coord && abs(vy - cy) <= 5) {
					h_cap += mat_cap_weight(ids_r[idx]);
					h_vox.push_back(idx);
				}
			}
			float h_load = MAX(4.5f, upper_mass * 0.019f * (1.0f + cant_dist * 0.28f));
			if (!h_vox.empty() && h_cap < h_load && h_cap < 22.0f) {
				overloaded = true;
				min_cap = h_cap;
				load_req = h_load;
				cut_normal = along_x ? Vector3((float)dir_sign, 0.0f, 0.0f) : Vector3(0.0f, 0.0f, (float)dir_sign);
				chosen_slice = h_vox;
			}
		}
	}

	if (!overloaded) return res;

	Vector3 fall_dir((float)(up_com_x - neck_cx), 0.0f, (float)(up_com_z - neck_cz));
	if (fall_dir.length_squared() < 0.04f) fall_dir = (std::abs(cut_normal.y) < 0.5f) ? cut_normal : Vector3(1.0f, 0.0f, 0.3f);
	fall_dir.y = 0.0f; fall_dir.normalize();

	std::vector<std::pair<float, int>> scored;
	scored.reserve(chosen_slice.size());
	for (int s_idx : chosen_slice) {
		int vx = s_idx % size_x, vy = (s_idx / size_x) % size_y, vz = s_idx / (size_x * size_y);
		float sc = (std::abs(cut_normal.y) > 0.5f)
			? (((float)vx - (float)neck_cx) * (-fall_dir.x) + ((float)vz - (float)neck_cz) * (-fall_dir.z))
			: ((float)vy * 1.5f);
		scored.push_back({sc, s_idx});
	}
	std::sort(scored.begin(), scored.end(), [](const std::pair<float, int>& a, const std::pair<float, int>& b) { return a.first > b.first; });
	PackedInt32Array slice_voxels;
	for (const auto& pr : scored) {
		int s_idx = pr.second;
		int vx = s_idx % size_x, vy = (s_idx / size_x) % size_y, vz = s_idx / (size_x * size_y);
		slice_voxels.push_back(chunk_gx_origin + vx);
		slice_voxels.push_back(vy);
		slice_voxels.push_back(chunk_gz_origin + vz);
		slice_voxels.push_back((int)ids_r[s_idx]);
	}

	res["overloaded"] = true;
	res["touches_ground"] = true;
	res["is_tree"] = false;
	res["material_class"] = mat_cls;
	res["cut_gy"] = cut_y;
	res["cut_normal"] = cut_normal;
	res["neck_center"] = gp + Vector3((float)neck_cx + 0.5f, (float)cut_y + 0.5f, (float)neck_cz + 0.5f) * voxel_scale;
	res["fall_dir"] = fall_dir;
	res["min_cap"] = min_cap;
	res["load_req"] = load_req;
	res["slice_voxels"] = slice_voxels;
	res["upper_voxel_count"] = upper_count;
	return res;
}

Dictionary VoxelBody3D::extract_structure_from_cut_v3(Vector3 world_hit_pos, int cut_gy, bool is_tree, Vector3 cut_normal) {
	Dictionary res;
	res["extracted"] = false;
	res["touches_border"] = false;
	res["is_tree"] = is_tree;
	wake_up();

	Vector3 gp = get_world_origin_safe();
	int cx = (int)std::floor((world_hit_pos.x - gp.x) / voxel_scale);
	int cy = (int)std::floor((world_hit_pos.y - gp.y) / voxel_scale);
	int cz = (int)std::floor((world_hit_pos.z - gp.z) / voxel_scale);
	uint8_t* ids_w = voxel_ids.ptrw();
	int32_t* dur_w = voxel_durability.ptrw();
	if (!ids_w) return res;

	auto is_tree_mat = [](uint8_t p) -> bool { return (p == 33 || p == 34 || p == 35 || p == 36 || p == 37 || p == 38); };
	auto is_solid_gen = [](uint8_t p) -> bool { return (p != 0 && p != 52 && p != 54 && p != 55); };
	auto match_mat = [&](uint8_t p) -> bool { return is_tree ? is_tree_mat(p) : (is_solid_gen(p) && !is_tree_mat(p)); };

	const bool horiz_cut = (!is_tree && std::abs(cut_normal.y) < 0.5f);
	const int min_ext_y = horiz_cut ? MAX(2, cy - 8) : MAX(2, cut_gy);
	const int max_ext_voxels = is_tree ? 48000 : 4000;

	int total = size_x * size_y * size_z;
	if ((int)s_bfs_stamp.size() < total) s_bfs_stamp.assign(total, 0);
	s_bfs_cur_id++; int ext_mark = s_bfs_cur_id;
	std::queue<int> eq;

	auto side_ok = [&](int vx, int vy, int vz) -> bool {
		if (vy < min_ext_y || vy >= size_y) return false;
		if (horiz_cut) {
			float proj = ((float)(vx - cx)) * cut_normal.x + ((float)(vz - cz)) * cut_normal.z;
			return proj >= 0.0f;
		}
		return true;
	};

	for (int dy = 0; dy <= 10; ++dy) {
		int vy = (horiz_cut ? cy : cut_gy) + dy;
		if (vy < min_ext_y || vy >= size_y) continue;
		for (int dz = -8; dz <= 8; ++dz) {
			int vz = cz + dz; if (vz < 0 || vz >= size_z) continue;
			for (int dx = -8; dx <= 8; ++dx) {
				int vx = cx + dx; if (vx < 0 || vx >= size_x) continue;
				if (!side_ok(vx, vy, vz)) continue;
				int idx = get_index(vx, vy, vz);
				if (match_mat(ids_w[idx]) && s_bfs_stamp[idx] != ext_mark) {
					s_bfs_stamp[idx] = ext_mark; eq.push(idx);
				}
			}
		}
		if (is_tree ? (eq.size() >= 6 || (dy >= 4 && !eq.empty())) : !eq.empty()) break;
	}
	if (eq.empty()) return res;

	const int dx6[6] = {1,-1,0,0,0,0}, dy6[6] = {0,0,1,-1,0,0}, dz6[6] = {0,0,0,0,1,-1};
	std::vector<int> collected;
	collected.reserve(is_tree ? 1024 : 256);
	bool touches_border = false;
	bool aborted_ground = false;
	int bx_min = size_x, bx_max = -1, by_min = size_y, by_max = -1, bz_min = size_z, bz_max = -1;
	double com_x = 0.0, com_z = 0.0;

	while (!eq.empty()) {
		int c = eq.front(); eq.pop();
		int vx = c % size_x, vy = (c / size_x) % size_y, vz = c / (size_x * size_y);
		if (!match_mat(ids_w[c])) continue;
		if (!is_tree && vy <= 4) { aborted_ground = true; break; }
		collected.push_back(c);
		if ((int)collected.size() >= max_ext_voxels) {
			if (!is_tree) { aborted_ground = true; break; }
			else break;
		}
		if (vx == 0 || vx == size_x - 1 || vz == 0 || vz == size_z - 1) touches_border = true;
		if (vx < bx_min) bx_min = vx;
		if (vx > bx_max) bx_max = vx;
		if (vy < by_min) by_min = vy;
		if (vy > by_max) by_max = vy;
		if (vz < bz_min) bz_min = vz;
		if (vz > bz_max) bz_max = vz;
		com_x += vx; com_z += vz;

		if (is_tree) {
			for (int dz = -1; dz <= 1; ++dz) {
				int nz = vz + dz; if (nz < 0 || nz >= size_z) continue;
				for (int dy = -1; dy <= 1; ++dy) {
					int ny = vy + dy; if (ny < min_ext_y || ny >= size_y) continue;
					for (int dx = -1; dx <= 1; ++dx) {
						if (dx == 0 && dy == 0 && dz == 0) continue;
						int nx = vx + dx; if (nx < 0 || nx >= size_x) continue;
						int ni = get_index(nx, ny, nz);
						if (s_bfs_stamp[ni] == ext_mark) continue;
						if (match_mat(ids_w[ni])) { s_bfs_stamp[ni] = ext_mark; eq.push(ni); }
					}
				}
			}
		} else {
			for (int d = 0; d < 6; ++d) {
				int nx = vx + dx6[d], ny = vy + dy6[d], nz = vz + dz6[d];
				if (nx < 0 || nx >= size_x || ny < min_ext_y || ny >= size_y || nz < 0 || nz >= size_z) continue;
				if (!side_ok(nx, ny, nz)) continue;
				int ni = get_index(nx, ny, nz);
				if (s_bfs_stamp[ni] == ext_mark) continue;
				if (match_mat(ids_w[ni])) { s_bfs_stamp[ni] = ext_mark; eq.push(ni); }
			}
		}
	}

	if (aborted_ground || collected.size() < 4) return res;

	PackedInt32Array struct_voxels;
	struct_voxels.resize((int64_t)collected.size() * 4);
	int32_t* sv_w = struct_voxels.ptrw();
	for (size_t i = 0; i < collected.size(); ++i) {
		int c = collected[i];
		int vx = c % size_x, vy = (c / size_x) % size_y, vz = c / (size_x * size_y);
		int64_t bi = (int64_t)i * 4;
		sv_w[bi] = chunk_gx_origin + vx;
		sv_w[bi + 1] = vy;
		sv_w[bi + 2] = chunk_gz_origin + vz;
		sv_w[bi + 3] = (int32_t)ids_w[c];
		ids_w[c] = 0; dur_w[c] = 0;
		if (vy < min_mined_y) min_mined_y = vy;
	}

	com_x /= (double)collected.size();
	com_z /= (double)collected.size();
	Vector3 fall_dir((float)(com_x - cx), 0.0f, (float)(com_z - cz));
	if (fall_dir.length_squared() < 0.04f) fall_dir = horiz_cut ? cut_normal : Vector3(1.0f, 0.0f, 0.35f);
	fall_dir.y = 0.0f; fall_dir.normalize();

	res["extracted"] = true;
	res["structure_voxels"] = struct_voxels;
	res["fall_dir"] = fall_dir;
	res["touches_border"] = touches_border;
	res["min_gpos"] = Vector3i(chunk_gx_origin + bx_min, by_min, chunk_gz_origin + bz_min);
	res["max_gpos"] = Vector3i(chunk_gx_origin + bx_max, by_max, chunk_gz_origin + bz_max);
	res["cut_gy"] = cut_gy;
	res["is_tree"] = is_tree;
	return res;
}

Dictionary VoxelBody3D::raycast_body_voxel_v3(Vector3 world_origin, Vector3 world_dir, float max_dist, Vector3 body_pos, Basis body_basis, Vector3 body_he) const {
	Dictionary res;
	res["hit"] = false;
	if (size_x <= 0 || size_y <= 0 || size_z <= 0 || voxel_ids.size() < size_x * size_y * size_z) return res;
	Vector3 wd = world_dir.normalized();
	if (wd.length_squared() < 0.0001f || max_dist <= 0.0f) return res;

	Basis b_inv = body_basis.inverse();
	Vector3 loc_o = cyd_b_mul(b_inv, world_origin - body_pos) + body_he;
	Vector3 loc_d = cyd_b_mul(b_inv, wd).normalized();
	Vector3 box_max((float)size_x * voxel_scale, (float)size_y * voxel_scale, (float)size_z * voxel_scale);

	float t_min = 0.0f, t_max = max_dist;
	for (int axis = 0; axis < 3; ++axis) {
		float o = loc_o[axis], d = loc_d[axis], bmax = box_max[axis];
		if (std::abs(d) < 1e-6f) {
			if (o < 0.0f || o > bmax) return res;
		} else {
			float inv_d = 1.0f / d;
			float t1 = (0.0f - o) * inv_d;
			float t2 = (bmax - o) * inv_d;
			if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; }
			if (t1 > t_min) t_min = t1;
			if (t2 < t_max) t_max = t2;
			if (t_min > t_max) return res;
		}
	}

	const uint8_t* ids_r = voxel_ids.ptr();
	float step = MAX(0.015f, voxel_scale * 0.22f);
	float t = MAX(0.0f, t_min - step * 0.5f);
	Vector3 p0 = loc_o + loc_d * t;
	Vector3i prev_v((int)std::floor(p0.x / voxel_scale), (int)std::floor(p0.y / voxel_scale), (int)std::floor(p0.z / voxel_scale));

	while (t <= t_max + step * 0.5f) {
		Vector3 p = loc_o + loc_d * t;
		int vx = (int)std::floor(p.x / voxel_scale);
		int vy = (int)std::floor(p.y / voxel_scale);
		int vz = (int)std::floor(p.z / voxel_scale);
		if (is_valid_coord(vx, vy, vz)) {
			uint8_t pid = ids_r[get_index(vx, vy, vz)];
			if (pid != 0 && pid != 52 && pid != 54 && pid != 55) {
				Vector3i cur_v(vx, vy, vz);
				Vector3i diff = prev_v - cur_v;
				Vector3 loc_n = -loc_d;
				if (std::abs(diff.x) >= std::abs(diff.y) && std::abs(diff.x) >= std::abs(diff.z) && diff.x != 0) loc_n = Vector3(diff.x > 0 ? 1.0f : -1.0f, 0.0f, 0.0f);
				else if (std::abs(diff.z) >= std::abs(diff.y) && diff.z != 0) loc_n = Vector3(0.0f, 0.0f, diff.z > 0 ? 1.0f : -1.0f);
				else if (diff.y != 0) loc_n = Vector3(0.0f, diff.y > 0 ? 1.0f : -1.0f, 0.0f);

				Vector3 world_hit = body_pos + cyd_b_mul(body_basis, p - body_he);
				Vector3 world_norm = cyd_b_mul(body_basis, loc_n).normalized();
				res["hit"] = true;
				res["distance"] = t;
				res["local_pos"] = cur_v;
				res["pixel_id"] = (int)pid;
				res["hit_point"] = world_hit;
				res["hit_normal"] = world_norm;
				return res;
			}
		}
		prev_v = Vector3i(vx, vy, vz);
		t += step;
	}
	return res;
}

Dictionary VoxelBody3D::raycast_voxel(Vector3 world_origin, Vector3 world_dir, float max_dist) const {
	Dictionary res; res["hit"] = false; Vector3 dir = world_dir.normalized(); if (dir.length_squared() < 0.0001f) return res;
	Vector3 local_start = (world_origin - get_world_origin_safe()) / voxel_scale, pos = local_start, step = dir * 0.42f;
	int max_steps = (int)((max_dist / voxel_scale) * 2.2f);
	Vector3i prev_voxel((int)std::floor(pos.x), (int)std::floor(pos.y), (int)std::floor(pos.z));
	const uint8_t* ids_r = voxel_ids.ptr();
	for (int i = 0; i < max_steps; ++i) {
		int vx = (int)std::floor(pos.x), vy = (int)std::floor(pos.y), vz = (int)std::floor(pos.z);
		if (is_valid_coord(vx, vy, vz)) {
			uint8_t id = ids_r[get_index(vx, vy, vz)];
			if (id != 0) {
				res["hit"] = true; res["voxel_pos"] = Vector3i(vx, vy, vz); res["prev_pos"] = prev_voxel;
				res["pixel_id"] = (int)id; res["durability"] = get_voxel_durability(vx, vy, vz); res["distance"] = (pos - local_start).length() * voxel_scale;
				return res;
			}
			prev_voxel = Vector3i(vx, vy, vz);
		}
		pos += step;
	}
	return res;
}

void VoxelBody3D::recalculate_mass_and_center() {
	if (is_terrain_chunk) { total_mass_pm = 1000000000LL; center_of_mass = Vector3(3.2f, 2.0f, 3.2f); return; }
	const uint8_t* ids_r = voxel_ids.ptr(); total_mass_pm = 0; double sx = 0.0, sy = 0.0, sz = 0.0;
	int y_lim = MIN(size_y - 1, max_filled_y);
	for (int z = 0; z < size_z; ++z)
		for (int y = 0; y <= y_lim; ++y)
			for (int x = 0; x < size_x; ++x) {
				uint8_t id = ids_r[get_index(x, y, z)];
				if (id != 0) { int32_t pm = PixelDatabase::get_pixel_fast(id).mass_pm; total_mass_pm += pm; sx += (double)x * pm; sy += (double)y * pm; sz += (double)z * pm; }
			}
	center_of_mass = (total_mass_pm > 0) ? Vector3((float)(sx/total_mass_pm)*voxel_scale, (float)(sy/total_mass_pm)*voxel_scale, (float)(sz/total_mass_pm)*voxel_scale) : Vector3(0,0,0);
}

void VoxelBody3D::build_mesh_arrays() {
	if (size_x <= 0 || size_y <= 0 || size_z <= 0 || voxel_ids.size() < size_x * size_y * size_z) {
		pending_vertices.resize(0);
		pending_normals.resize(0);
		pending_uvs.resize(0);
		pending_colors.resize(0);
		pending_indices.resize(0);
		return;
	}
	const uint8_t* ids_r = voxel_ids.ptr();
	bool has_dur = (!is_sleeping && voxel_durability.size() == voxel_ids.size());
	const int32_t* dur_r = has_dur ? voxel_durability.ptr() : nullptr;
	const float s = voxel_scale;
	int y_lim = MIN(size_y - 1, max_filled_y);
	if (y_lim < 0) {
		pending_vertices.resize(0);
		pending_normals.resize(0);
		pending_uvs.resize(0);
		pending_colors.resize(0);
		pending_indices.resize(0);
		return;
	}
	const int y_stride = size_x;
	const int z_stride = size_x * size_y;
	int eff_min_y = (min_mined_y < 999) ? MIN(min_terrain_y, min_mined_y) : min_terrain_y;
	int y_solid_bottom = is_terrain_chunk ? MAX(1, eff_min_y - 2) : 0;
	int surf_band_top = MIN(y_lim, max_terrain_y + 2);
	struct MeshQuad {
		Vector3 v0, v1, v2, v3, norm;
		Color col;
		Vector2 uv0, uv1, uv2, uv3;
	};
	std::vector<MeshQuad> quads;
	quads.reserve(is_terrain_chunk ? 32768 : 1536);
	auto is_foliage_blade = [](uint8_t pid) -> bool { return (pid == 52 || pid == 54 || pid == 55); };
	auto get_key = [&](int x, int y, int z, int idx) -> uint16_t {
		uint8_t id = ids_r[idx]; if (id == 0) return 0;
		int hp_b = 4; if (has_dur) { int32_t md = PixelDatabase::get_pixel_fast(id).max_durability; hp_b = (md > 0) ? CLAMP((dur_r[idx] * 4) / md, 1, 4) : 4; }
		int grain = 1;
		if (id == 34) grain = (int)(cyd_fast_hash(x >> 1, y / 6, z >> 1, 11) * 3.0f);
		return ((uint16_t)id << 3) | (uint16_t)CLAMP(hp_b * 2 + grain - 2, 1, 7);
	};
	auto key_to_color = [&](uint16_t key, float dir_light) -> Color {
		uint8_t pid = (uint8_t)(key >> 3);
		const PixelProperties& p = PixelDatabase::get_pixel_fast(pid);
		float dl_eff = (pid == 51 && dir_light > 0.50f && dir_light < 0.90f) ? (0.55f * dir_light + 0.45f * 0.90f) : dir_light;
		float r = (0.46f + 0.54f * ((float)(key & 7) / 7.0f)) * dl_eff; return Color(p.r * r, p.g * r, p.b * r, 1.0f);
	};
	auto add_quad_uv = [&](const Vector3& v0, const Vector3& v1, const Vector3& v2, const Vector3& v3, const Vector3& norm, const Color& col, const Vector2& uv0, const Vector2& uv1, const Vector2& uv2, const Vector2& uv3) {
		quads.push_back(MeshQuad{v0, v1, v2, v3, norm, col, uv0, uv1, uv2, uv3});
	};
	std::vector<uint16_t> mask_xz(size_x * size_z, 0);
	for (int dir = 0; dir < 2; ++dir) {
		int dy = (dir == 0) ? 1 : -1; float dl = (dir == 0) ? 0.96f : 0.45f;
		int y_off = dy * y_stride;
		for (int y = y_solid_bottom; y <= y_lim; ++y) {
			int x0_b = 0, x1_b = size_x - 1, z0_b = 0, z1_b = size_z - 1;
			if (is_terrain_chunk && y > surf_band_top) { if (high_max_x < high_min_x) break; x0_b = MAX(0, high_min_x); x1_b = MIN(size_x - 1, high_max_x); z0_b = MAX(0, high_min_z); z1_b = MIN(size_z - 1, high_max_z); }
			bool any = false, y_bound_edge = (y + dy < 0 || y + dy >= size_y);
			for (int z = z0_b; z <= z1_b; ++z) {
				int idx_row = y * y_stride + z * z_stride;
				int mask_row = z * size_x;
				for (int x = x0_b; x <= x1_b; ++x) {
					int idx = idx_row + x; uint16_t k = 0;
					if (ids_r[idx] != 0 && (y_bound_edge || ids_r[idx + y_off] == 0)) { k = get_key(x, y, z, idx); any = true; }
					mask_xz[x + mask_row] = k;
				}
			}
			if (!any) continue;
			for (int z = z0_b; z <= z1_b; ++z)
				for (int x = x0_b; x <= x1_b; ++x) {
					uint16_t k = mask_xz[x + z * size_x]; if (k == 0) continue;
					int w = 1; while (x + w <= x1_b && mask_xz[(x + w) + z * size_x] == k) w++;
					int h = 1; while (z + h <= z1_b) { bool ok = true; for (int kx = 0; kx < w; ++kx) if (mask_xz[(x + kx) + (z + h) * size_x] != k) { ok = false; break; } if (!ok) break; h++; }
					for (int dz = 0; dz < h; ++dz) for (int dx = 0; dx < w; ++dx) mask_xz[(x + dx) + (z + dz) * size_x] = 0;
					float x0 = x * s, x1 = (x + w) * s, z0 = z * s, z1 = (z + h) * s, yf = (dir == 0 ? (y + 1) : y) * s; Color col = key_to_color(k, dl);
					uint8_t pid_q = (uint8_t)(k >> 3);
					Vector2 uv_top = is_foliage_blade(pid_q) ? Vector2(1.0f, dir == 0 ? 1.0f : 0.0f) : Vector2(0.0f, 0.0f);
					if (dir == 0) add_quad_uv(Vector3(x0, yf, z1), Vector3(x0, yf, z0), Vector3(x1, yf, z0), Vector3(x1, yf, z1), Vector3(0, 1, 0), col, uv_top, uv_top, uv_top, uv_top);
					else add_quad_uv(Vector3(x0, yf, z0), Vector3(x0, yf, z1), Vector3(x1, yf, z1), Vector3(x1, yf, z0), Vector3(0, -1, 0), col, uv_top, uv_top, uv_top, uv_top);
				}
		}
	}
	int y_count = y_lim + 1; std::vector<uint16_t> mask_xy(size_x * y_count, 0);
	for (int dir = 0; dir < 2; ++dir) {
		int dz_s = (dir == 0) ? 1 : -1; float dl = (dir == 0) ? 0.85f : 0.66f;
		int z_off = dz_s * z_stride;
		for (int z = 0; z < size_z; ++z) {
			bool at_border = (z + dz_s < 0 || z + dz_s >= size_z);
			int z_ylim = (is_terrain_chunk && (z < high_min_z - 1 || z > high_max_z + 1)) ? surf_band_top : y_lim;
			int min_act_y = z_ylim + 1, max_act_y = -1;
			for (int x = 0; x < size_x; ++x) {
				int col_ylim = (is_terrain_chunk && (x < high_min_x - 1 || x > high_max_x + 1 || z < high_min_z - 1 || z > high_max_z + 1)) ? surf_band_top : z_ylim;
				int neighbor_surf_y = (is_terrain_chunk && at_border) ? cyd_get_global_terrain_y(chunk_gx_origin + x, chunk_gz_origin + z + dz_s, cached_world_seed) : -1;
				int base_xz = x + z * z_stride;
				for (int y = y_solid_bottom; y <= col_ylim; ++y) {
					int idx = base_xz + y * y_stride;
					if (ids_r[idx] != 0) {
						bool exposed = at_border ? (y > neighbor_surf_y || y >= min_mined_y - 1) : (ids_r[idx + z_off] == 0);
						if (exposed) {
							mask_xy[x + y * size_x] = get_key(x, y, z, idx);
							if (y < min_act_y) min_act_y = y;
							if (y > max_act_y) max_act_y = y;
						}
					}
				}
			}
			if (max_act_y < min_act_y) continue;
			for (int y = min_act_y; y <= max_act_y; ++y)
				for (int x = 0; x < size_x; ++x) {
					uint16_t k = mask_xy[x + y * size_x]; if (k == 0) continue;
					int w = 1; while (x + w < size_x && mask_xy[(x + w) + y * size_x] == k) w++;
					int h = 1; while (y + h <= max_act_y) { bool ok = true; for (int kx = 0; kx < w; ++kx) if (mask_xy[(x + kx) + (y + h) * size_x] != k) { ok = false; break; } if (!ok) break; h++; }
					for (int dy = 0; dy < h; ++dy) for (int dx = 0; dx < w; ++dx) mask_xy[(x + dx) + (y + dy) * size_x] = 0;
					float x0 = x * s, x1 = (x + w) * s, y0 = y * s, y1 = (y + h) * s, zf = (dir == 0 ? (z + 1) : z) * s; Color col = key_to_color(k, dl);
					uint8_t pid_q = (uint8_t)(k >> 3);
					Vector2 uv_bot(0.0f, 0.0f), uv_top(0.0f, 0.0f);
					if (is_foliage_blade(pid_q)) {
						bool b_below = (y > 0) && is_foliage_blade(ids_r[get_index(x, y - 1, z)]);
						bool b_above = (y + h < size_y) && is_foliage_blade(ids_r[get_index(x, y + h, z)]);
						uv_bot = Vector2(1.0f, b_below ? 0.55f : 0.0f);
						uv_top = Vector2(1.0f, b_above ? 0.55f : 1.0f);
					}
					if (dir == 0) add_quad_uv(Vector3(x0, y0, zf), Vector3(x0, y1, zf), Vector3(x1, y1, zf), Vector3(x1, y0, zf), Vector3(0, 0, 1), col, uv_bot, uv_top, uv_top, uv_bot);
					else add_quad_uv(Vector3(x1, y0, zf), Vector3(x1, y1, zf), Vector3(x0, y1, zf), Vector3(x0, y0, zf), Vector3(0, 0, -1), col, uv_bot, uv_top, uv_top, uv_bot);
				}
		}
	}
	std::vector<uint16_t> mask_zy(size_z * y_count, 0);
	for (int dir = 0; dir < 2; ++dir) {
		int dx_s = (dir == 0) ? 1 : -1; float dl = (dir == 0) ? 0.78f : 0.72f;
		for (int x = 0; x < size_x; ++x) {
			bool at_border = (x + dx_s < 0 || x + dx_s >= size_x);
			int x_ylim = (is_terrain_chunk && (x < high_min_x - 1 || x > high_max_x + 1)) ? surf_band_top : y_lim;
			int min_act_y = x_ylim + 1, max_act_y = -1;
			for (int z = 0; z < size_z; ++z) {
				int col_ylim = (is_terrain_chunk && (z < high_min_z - 1 || z > high_max_z + 1 || x < high_min_x - 1 || x > high_max_x + 1)) ? surf_band_top : x_ylim;
				int neighbor_surf_y = (is_terrain_chunk && at_border) ? cyd_get_global_terrain_y(chunk_gx_origin + x + dx_s, chunk_gz_origin + z, cached_world_seed) : -1;
				int base_xz = x + z * z_stride;
				for (int y = y_solid_bottom; y <= col_ylim; ++y) {
					int idx = base_xz + y * y_stride;
					if (ids_r[idx] != 0) {
						bool exposed = at_border ? (y > neighbor_surf_y || y >= min_mined_y - 1) : (ids_r[idx + dx_s] == 0);
						if (exposed) {
							mask_zy[z + y * size_z] = get_key(x, y, z, idx);
							if (y < min_act_y) min_act_y = y;
							if (y > max_act_y) max_act_y = y;
						}
					}
				}
			}
			if (max_act_y < min_act_y) continue;
			for (int y = min_act_y; y <= max_act_y; ++y)
				for (int z = 0; z < size_z; ++z) {
					uint16_t k = mask_zy[z + y * size_z]; if (k == 0) continue;
					int w = 1; while (z + w < size_z && mask_zy[(z + w) + y * size_z] == k) w++;
					int h = 1; while (y + h <= max_act_y) { bool ok = true; for (int kz = 0; kz < w; ++kz) if (mask_zy[(z + kz) + (y + h) * size_z] != k) { ok = false; break; } if (!ok) break; h++; }
					for (int dy = 0; dy < h; ++dy) for (int dz = 0; dz < w; ++dz) mask_zy[(z + dz) + (y + dy) * size_z] = 0;
					float z0 = z * s, z1 = (z + w) * s, y0 = y * s, y1 = (y + h) * s, xf = (dir == 0 ? (x + 1) : x) * s; Color col = key_to_color(k, dl);
					uint8_t pid_q = (uint8_t)(k >> 3);
					Vector2 uv_bot(0.0f, 0.0f), uv_top(0.0f, 0.0f);
					if (is_foliage_blade(pid_q)) {
						bool b_below = (y > 0) && is_foliage_blade(ids_r[get_index(x, y - 1, z)]);
						bool b_above = (y + h < size_y) && is_foliage_blade(ids_r[get_index(x, y + h, z)]);
						uv_bot = Vector2(1.0f, b_below ? 0.55f : 0.0f);
						uv_top = Vector2(1.0f, b_above ? 0.55f : 1.0f);
					}
					if (dir == 0) add_quad_uv(Vector3(xf, y0, z1), Vector3(xf, y1, z1), Vector3(xf, y1, z0), Vector3(xf, y0, z0), Vector3(1, 0, 0), col, uv_bot, uv_top, uv_top, uv_bot);
					else add_quad_uv(Vector3(xf, y0, z0), Vector3(xf, y1, z0), Vector3(xf, y1, z1), Vector3(xf, y0, z1), Vector3(-1, 0, 0), col, uv_bot, uv_top, uv_top, uv_bot);
				}
		}
	}
	const int64_t qcount = (int64_t)quads.size();
	const int64_t vcount = qcount * 4;
	const int64_t icount = qcount * 6;
	pending_vertices.resize(vcount);
	pending_normals.resize(vcount);
	pending_uvs.resize(vcount);
	pending_colors.resize(vcount);
	pending_indices.resize(icount);
	if (vcount > 0) {
		Vector3* pv = pending_vertices.ptrw();
		Vector3* pn = pending_normals.ptrw();
		Vector2* pu = pending_uvs.ptrw();
		Color* pc = pending_colors.ptrw();
		int32_t* pi = pending_indices.ptrw();
		for (int64_t qi = 0; qi < qcount; ++qi) {
			const MeshQuad& q = quads[(size_t)qi];
			const int64_t vb = qi * 4;
			const int64_t ib = qi * 6;
			const int32_t vbase = (int32_t)vb;
			pv[vb + 0] = q.v0; pv[vb + 1] = q.v1; pv[vb + 2] = q.v2; pv[vb + 3] = q.v3;
			pu[vb + 0] = q.uv0; pu[vb + 1] = q.uv1; pu[vb + 2] = q.uv2; pu[vb + 3] = q.uv3;
			for (int j = 0; j < 4; ++j) {
				pn[vb + j] = q.norm;
				pc[vb + j] = q.col;
			}
			pi[ib + 0] = vbase + 0; pi[ib + 1] = vbase + 1; pi[ib + 2] = vbase + 2;
			pi[ib + 3] = vbase + 0; pi[ib + 4] = vbase + 2; pi[ib + 5] = vbase + 3;
		}
	}
}

void VoxelBody3D::commit_mesh_arrays() {
	ensure_render_resources();
	voxel_mesh->clear_surfaces();
	if (pending_vertices.size() > 0) {
		Array sa;
		sa.resize(Mesh::ARRAY_MAX);
		sa[Mesh::ARRAY_VERTEX] = pending_vertices;
		sa[Mesh::ARRAY_NORMAL] = pending_normals;
		if (pending_uvs.size() == pending_vertices.size()) {
			sa[Mesh::ARRAY_TEX_UV] = pending_uvs;
		}
		sa[Mesh::ARRAY_COLOR] = pending_colors;
		if (pending_indices.size() > 0) {
			sa[Mesh::ARRAY_INDEX] = pending_indices;
		}
		voxel_mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, sa);
	}
	pending_vertices.resize(0);
	pending_normals.resize(0);
	pending_uvs.resize(0);
	pending_colors.resize(0);
	pending_indices.resize(0);
	async_generation_ready.store(false, std::memory_order_release);
}

void VoxelBody3D::rebuild_mesh() {
	build_mesh_arrays();
	commit_mesh_arrays();
}

Dictionary VoxelBody3D::apply_impact_damage(Vector3i hit_pos, int contact_radius, int attacker_pixel_id, float impact_speed, float attacker_mass_pm, float k_forma, float damage_scale, int light_level) {
	wake_up(); s_last_damaged_body = this; s_last_destroyed.clear();
	Dictionary result; uint8_t* ids_w = voxel_ids.ptrw(); int32_t* dur_w = voxel_durability.ptrw();
	float attacker_hardness = 10.0f; int32_t attacker_max_dur = 180;
	if (attacker_pixel_id > 0 && attacker_pixel_id <= 130) {
		const PixelProperties& ap = PixelDatabase::get_pixel_fast((uint8_t)attacker_pixel_id);
		attacker_hardness = (float)ap.hardness; attacker_max_dur = ap.max_durability;
		if (attacker_pixel_id == 31) attacker_hardness = (light_level <= 0) ? 50.0f : ((light_level == 1) ? 100.0f : ((light_level == 2) ? 500.0f : 650.0f));
	}
	bool bare_hand = (attacker_pixel_id == 88 || attacker_pixel_id == 124 || attacker_pixel_id == 126);
	float m_speed = (impact_speed < 50.0f) ? MAX(0.05f, 1.0f - (50.0f - impact_speed) * 0.02f) : (1.0f + (impact_speed - 50.0f) * 0.005f);
	float d_nyers = (attacker_hardness * m_speed * (1.0f + attacker_mass_pm * 0.005f) * damage_scale) + kint_stored_damage;
	if (kint_stored_damage > 0.0f) { kint_stored_damage = 0.0f; kint_timer = 0.0f; }
	auto is_exposed_to_air = [&](int x, int y, int z) -> bool {
		const int dx[6] = {1,-1,0,0,0,0}, dy[6] = {0,0,1,-1,0,0}, dz[6] = {0,0,0,0,1,-1};
		for (int d = 0; d < 6; ++d) { int nx = x + dx[d], ny = y + dy[d], nz = z + dz[d]; if (!is_valid_coord(nx, ny, nz) || ids_w[get_index(nx, ny, nz)] == 0) return true; }
		return false;
	};
	int r = MAX(0, contact_radius), r_shock = r + 2; std::vector<int> layer_vox[4];
	for (int dz = -r_shock; dz <= r_shock; ++dz)
		for (int dy = -r_shock; dy <= r_shock; ++dy)
			for (int dx = -r_shock; dx <= r_shock; ++dx) {
				int d2 = dx*dx + dy*dy + dz*dz; if (d2 > r_shock * r_shock) continue;
				int vx = hit_pos.x + dx, vy = hit_pos.y + dy, vz = hit_pos.z + dz; if (!is_valid_coord(vx, vy, vz)) continue;
				int idx = get_index(vx, vy, vz); if (ids_w[idx] == 0) continue;
				int layer = (d2 <= r * r && is_exposed_to_air(vx, vy, vz)) ? 0 : CLAMP((int)std::ceil(std::sqrt((float)d2) - (float)r), 1, 3);
				layer_vox[layer].push_back(idx);
			}
	int n_kontakt = MAX(1, (int)layer_vox[0].size()), destroyed_count = 0, damaged_count = 0;
	float e_base = d_nyers / (1.0f + (float)(n_kontakt - 1) * k_forma), max_recoil = 0.0f;
	const float shock_atten[4] = {1.0f, 0.42f, 0.16f, 0.05f};
	bool instakill = false, bleeding = false, jap_severed = false;
	for (int L = 0; L < 4; ++L) {
		float e_layer = e_base * shock_atten[L]; if (e_layer < 0.5f) break;
		for (size_t i = 0; i < layer_vox[L].size(); ++i) {
			int idx = layer_vox[L][i]; uint8_t tid = ids_w[idx]; if (tid == 0) continue;
			const PixelProperties& tp = PixelDatabase::get_pixel_fast(tid);
			float eff_ak = (float)tp.ak_threshold;
			if (bare_hand && (tid == 33 || tid == 17 || (tid >= 24 && tid <= 31))) eff_ak = 999999.0f;
			if (L == 0) { float hr = (float)tp.hardness / MAX(1.0f, attacker_hardness), recoil = e_layer * (hr * hr); if (recoil > max_recoil) max_recoil = recoil; }
			float net_dmg = e_layer - eff_ak; if (net_dmg <= 0.0f) continue;
			dur_w[idx] -= (int32_t)std::round(net_dmg); damaged_count++;
			if (dur_w[idx] <= 0) {
				if (attacker_pixel_id == 29 && tp.max_durability < attacker_max_dur) { kint_stored_damage = (float)(attacker_max_dur - tp.max_durability); kint_timer = 5.0f; max_recoil = 0.0f; }
				if (tid == 68 || tid == 69) instakill = true;
				if (tid == 76) bleeding = true;
				if (tid == 94) jap_severed = true;
				int vy = (idx / size_x) % size_y; if (is_terrain_chunk && vy < min_mined_y) min_mined_y = vy;
				ids_w[idx] = 0; dur_w[idx] = 0; destroyed_count++; s_last_destroyed.push_back(idx);
			}
		}
	}
	float kb = (total_mass_pm > 0) ? ((d_nyers * (1.0f + (float)n_kontakt * 0.02f)) / (float)total_mass_pm) : 0.0f;
	if (damaged_count > 0 || destroyed_count > 0) { if (destroyed_count > 0) recalculate_mass_and_center(); rebuild_mesh(); }
	result["d_nyers"] = d_nyers; result["e_pixel"] = e_base; result["n_kontakt"] = n_kontakt; result["damaged_count"] = damaged_count; result["destroyed_count"] = destroyed_count;
	result["recoil_damage"] = max_recoil; result["knockback_speed"] = kb; result["kint_stored_damage"] = kint_stored_damage; result["instakill"] = instakill; result["bleeding"] = bleeding; result["jap_severed"] = jap_severed;
	return result;
}

Dictionary VoxelBody3D::update_kint_timer(float delta) {
	Dictionary res; res["shockwave_discharged"] = false; res["shockwave_power"] = 0.0f;
	if (kint_timer > 0.0f) { kint_timer -= delta; if (kint_timer <= 0.0f) { res["shockwave_discharged"] = true; res["shockwave_power"] = kint_stored_damage; kint_stored_damage = 0.0f; kint_timer = 0.0f; } }
	res["kint_remaining_time"] = kint_timer; res["kint_stored_damage"] = kint_stored_damage;
	return res;
}

Array VoxelBody3D::check_and_extract_disconnected_bodies() {
	wake_up(); Array detached; int total = size_x * size_y * size_z;
	uint8_t* ids_w = voxel_ids.ptrw(); int32_t* dur_w = voxel_durability.ptrw();
	const int dx[6] = {1,-1,0,0,0,0}, dy[6] = {0,0,1,-1,0,0}, dz[6] = {0,0,0,0,1,-1};
	if (is_terrain_chunk) {
		if (s_last_damaged_body != this || s_last_destroyed.empty()) return detached;
		if ((int)s_bfs_stamp.size() < total) s_bfs_stamp.assign(total, 0);
		std::vector<int> seeds; s_bfs_cur_id++; int seed_mark = s_bfs_cur_id;
		for (size_t i = 0; i < s_last_destroyed.size(); ++i) {
			int idx = s_last_destroyed[i], cx = idx % size_x, cy = (idx / size_x) % size_y, cz = idx / (size_x * size_y);
			for (int d = 0; d < 6; ++d) {
				int nx = cx + dx[d], ny = cy + dy[d], nz = cz + dz[d];
				if (is_valid_coord(nx, ny, nz)) { int ni = get_index(nx, ny, nz); if (ids_w[ni] != 0 && s_bfs_stamp[ni] != seed_mark) { s_bfs_stamp[ni] = seed_mark; seeds.push_back(ni); } }
			}
		}
		s_last_destroyed.clear(); const int MAX_TERRAIN_CLUSTER = 1400; std::vector<int> resolved; bool any_extracted = false;
		for (size_t s = 0; s < seeds.size(); ++s) {
			int start_idx = seeds[s]; if (ids_w[start_idx] == 0) continue;
			bool skip = false; for (size_t r = 0; r < resolved.size(); ++r) if (s_bfs_stamp[start_idx] == resolved[r]) { skip = true; break; }
			if (skip) continue;
			s_bfs_cur_id++; int cur_mark = s_bfs_cur_id; std::vector<int> comp; comp.reserve(256); std::queue<int> q; q.push(start_idx); s_bfs_stamp[start_idx] = cur_mark; bool anchored = false;
			while (!q.empty()) {
				int c = q.front(); q.pop(); comp.push_back(c);
				int cx = c % size_x, cy = (c / size_x) % size_y, cz = c / (size_x * size_y);
				if (cy <= min_terrain_y || cx == 0 || cx == size_x - 1 || cz == 0 || cz == size_z - 1 || (int)comp.size() >= MAX_TERRAIN_CLUSTER) { anchored = true; break; }
				for (int d = 0; d < 6; ++d) {
					int nx = cx + dx[d], ny = cy + dy[d], nz = cz + dz[d];
					if (is_valid_coord(nx, ny, nz)) { int ni = get_index(nx, ny, nz); if (ids_w[ni] != 0 && s_bfs_stamp[ni] != cur_mark) { s_bfs_stamp[ni] = cur_mark; q.push(ni); } }
				}
			}
			resolved.push_back(cur_mark);
			if (!anchored && !comp.empty()) {
				PackedInt32Array c_ids;
				for (size_t k = 0; k < comp.size(); ++k) {
					int idx = comp[k], vy = (idx / size_x) % size_y; if (vy < min_mined_y) min_mined_y = vy;
					c_ids.push_back(idx % size_x); c_ids.push_back(vy); c_ids.push_back(idx / (size_x * size_y)); c_ids.push_back(ids_w[idx]); ids_w[idx] = 0; dur_w[idx] = 0;
				}
				detached.push_back(c_ids); any_extracted = true;
			}
		}
		if (any_extracted) rebuild_mesh();
		return detached;
	}
	std::vector<uint8_t> visited(total, 0); std::vector<std::vector<int>> comps;
	for (int i = 0; i < total; ++i) {
		if (ids_w[i] == 0 || visited[i]) continue;
		std::vector<int> cl; std::queue<int> q; q.push(i); visited[i] = 1;
		while (!q.empty()) {
			int c = q.front(); q.pop(); cl.push_back(c);
			int cx = c % size_x, cy = (c / size_x) % size_y, cz = c / (size_x * size_y);
			for (int d = 0; d < 6; ++d) {
				int nx = cx + dx[d], ny = cy + dy[d], nz = cz + dz[d];
				if (is_valid_coord(nx, ny, nz)) { int ni = get_index(nx, ny, nz); if (ids_w[ni] != 0 && !visited[ni]) { visited[ni] = 1; q.push(ni); } }
			}
		}
		comps.push_back(cl);
	}
	if (comps.size() > 1) {
		size_t max_i = 0; for (size_t i = 1; i < comps.size(); ++i) if (comps[i].size() > comps[max_i].size()) max_i = i;
		for (size_t i = 0; i < comps.size(); ++i) {
			if (i == max_i) continue;
			PackedInt32Array c_ids;
			for (int idx : comps[i]) { c_ids.push_back(idx % size_x); c_ids.push_back((idx / size_x) % size_y); c_ids.push_back(idx / (size_x * size_y)); c_ids.push_back(ids_w[idx]); ids_w[idx] = 0; dur_w[idx] = 0; }
			detached.push_back(c_ids);
		}
		recalculate_mass_and_center(); rebuild_mesh();
	}
	return detached;
}

void VoxelBody3D::_bind_methods() {
	ClassDB::bind_method(D_METHOD("initialize_grid", "size_x", "size_y", "size_z", "voxel_scale"), &VoxelBody3D::initialize_grid, DEFVAL(0.1f));
	ClassDB::bind_method(D_METHOD("wake_up"), &VoxelBody3D::wake_up);
	ClassDB::bind_method(D_METHOD("sleep_sector"), &VoxelBody3D::sleep_sector);
	ClassDB::bind_method(D_METHOD("is_sector_sleeping"), &VoxelBody3D::is_sector_sleeping);
	ClassDB::bind_method(D_METHOD("build_next_tree_archetype"), &VoxelBody3D::build_next_tree_archetype);
	ClassDB::bind_method(D_METHOD("ensure_tree_archetypes", "target_count"), &VoxelBody3D::ensure_tree_archetypes);
	ClassDB::bind_method(D_METHOD("get_built_tree_archetypes_count"), &VoxelBody3D::get_built_tree_archetypes_count);
	ClassDB::bind_method(D_METHOD("refresh_tree_archetype_mesh"), &VoxelBody3D::refresh_tree_archetype_mesh);
	ClassDB::bind_method(D_METHOD("fill_block", "pixel_id"), &VoxelBody3D::fill_block);
	ClassDB::bind_method(D_METHOD("fill_box", "min_pos", "max_pos", "pixel_id"), &VoxelBody3D::fill_box);
	ClassDB::bind_method(D_METHOD("set_voxel", "x", "y", "z", "pixel_id"), &VoxelBody3D::set_voxel);
	ClassDB::bind_method(D_METHOD("get_voxel", "x", "y", "z"), &VoxelBody3D::get_voxel);
	ClassDB::bind_method(D_METHOD("get_voxel_durability", "x", "y", "z"), &VoxelBody3D::get_voxel_durability);
	ClassDB::bind_method(D_METHOD("get_surface_y", "x", "z"), &VoxelBody3D::get_surface_y);
	ClassDB::bind_method(D_METHOD("check_cylinder_collision", "world_feet_pos", "radius", "height"), &VoxelBody3D::check_cylinder_collision);
	ClassDB::bind_method(D_METHOD("get_ground_y_near", "world_x", "current_feet_y", "world_z"), &VoxelBody3D::get_ground_y_near);
	ClassDB::bind_method(D_METHOD("check_obb_collision_v3", "box_center", "box_basis", "half_ext", "min_world_y", "skin"), &VoxelBody3D::check_obb_collision_v3, DEFVAL(-9999.0f), DEFVAL(0.0006f));
	ClassDB::bind_method(D_METHOD("compute_obb_pushout_v3", "box_center", "box_basis", "half_ext", "min_world_y", "skin", "horizontal_only"), &VoxelBody3D::compute_obb_pushout_v3, DEFVAL(-9999.0f), DEFVAL(0.0006f), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("resolve_debris_voxels_world_v3", "piv_pos", "piv_basis", "half_ext", "frag_scale", "local_voxels_packed", "skin"), &VoxelBody3D::resolve_debris_voxels_world_v3, DEFVAL(0.0006f));
	ClassDB::bind_method(D_METHOD("extract_surface_voxels_packed"), &VoxelBody3D::extract_surface_voxels_packed);
	ClassDB::bind_method(D_METHOD("resolve_cylinder_vs_body_v3", "cyl_feet_pos", "cyl_radius", "cyl_height", "body_pos", "body_basis", "body_he"), &VoxelBody3D::resolve_cylinder_vs_body_v3);
	ClassDB::bind_method(D_METHOD("check_point_in_body_v3", "world_pt", "body_pos", "body_basis", "body_he"), &VoxelBody3D::check_point_in_body_v3);
	ClassDB::bind_method(D_METHOD("probe_body_floor_y_v3", "wx", "max_y", "wz", "body_pos", "body_basis", "body_he"), &VoxelBody3D::probe_body_floor_y_v3);
	ClassDB::bind_static_method("VoxelBody3D", D_METHOD("resolve_body_pair_v3", "pos1", "b1", "he1", "fs1", "body1_obj", "surf1_packed", "pos2", "b2", "he2", "fs2", "body2_obj", "surf2_packed", "skin"), &VoxelBody3D::resolve_body_pair_v3, DEFVAL(0.0006f));
	ClassDB::bind_static_method("VoxelBody3D", D_METHOD("compute_hand_surface_offset_v3", "piv_basis", "half_ext", "frag_scale", "local_voxels_packed", "hand_dir", "skin"), &VoxelBody3D::compute_hand_surface_offset_v3, DEFVAL(0.0006f));
	ClassDB::bind_static_method("VoxelBody3D", D_METHOD("resolve_debris_pair_v3", "pos1", "b1", "he1", "fs1", "vox1_packed", "pos2", "b2", "he2", "fs2", "vox2_packed", "skin"), &VoxelBody3D::resolve_debris_pair_v3, DEFVAL(0.0006f));
	ClassDB::bind_static_method("VoxelBody3D", D_METHOD("analyze_debris_body_v3", "local_voxels_packed", "grid_size", "frag_scale", "half_ext"), &VoxelBody3D::analyze_debris_body_v3);
	ClassDB::bind_static_method("VoxelBody3D", D_METHOD("evaluate_ground_balance_v3", "b", "he", "phys_data"), &VoxelBody3D::evaluate_ground_balance_v3);
	ClassDB::bind_method(D_METHOD("evaluate_real_support_and_balance_v3", "piv_pos", "piv_basis", "half_ext", "frag_scale", "local_voxels_packed", "phys_data"), &VoxelBody3D::evaluate_real_support_and_balance_v3);
	ClassDB::bind_static_method("VoxelBody3D", D_METHOD("evaluate_support_points_balance_v3", "piv_pos", "piv_basis", "com_local", "mass_kg", "support_pts"), &VoxelBody3D::evaluate_support_points_balance_v3);
	ClassDB::bind_method(D_METHOD("mine_crater_v3", "world_hit_pos", "radius_lim", "radius_sq", "base_damage", "max_destroy_voxels", "allow_tree_core", "defer_rebuild"), &VoxelBody3D::mine_crater_v3, DEFVAL(14), DEFVAL(false), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("evaluate_and_extract_tree_collapse_v3", "world_hit_pos"), &VoxelBody3D::evaluate_and_extract_tree_collapse_v3);
	ClassDB::bind_method(D_METHOD("evaluate_structure_stress_v3", "world_hit_pos", "mode_hint"), &VoxelBody3D::evaluate_structure_stress_v3, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("extract_structure_from_cut_v3", "world_hit_pos", "cut_gy", "is_tree", "cut_normal"), &VoxelBody3D::extract_structure_from_cut_v3, DEFVAL(Vector3(0, 1, 0)));
	ClassDB::bind_method(D_METHOD("raycast_body_voxel_v3", "world_origin", "world_dir", "max_dist", "body_pos", "body_basis", "body_he"), &VoxelBody3D::raycast_body_voxel_v3);
	ClassDB::bind_method(D_METHOD("generate_biome1_sector", "chunk_x", "chunk_z", "world_seed"), &VoxelBody3D::generate_biome1_sector);
	ClassDB::bind_method(D_METHOD("generate_biome1_sector_async", "chunk_x", "chunk_z", "world_seed"), &VoxelBody3D::generate_biome1_sector_async);
	ClassDB::bind_method(D_METHOD("set_world_seed", "world_seed"), &VoxelBody3D::set_world_seed);
	ClassDB::bind_method(D_METHOD("generate_distant_horizon_mesh", "center_wx", "center_wz", "inner_radius"), &VoxelBody3D::generate_distant_horizon_mesh);
	ClassDB::bind_method(D_METHOD("generate_distant_horizon_mesh_async", "center_wx", "center_wz", "inner_radius"), &VoxelBody3D::generate_distant_horizon_mesh_async);
	ClassDB::bind_method(D_METHOD("build_mesh_arrays"), &VoxelBody3D::build_mesh_arrays);
	ClassDB::bind_method(D_METHOD("commit_mesh_arrays"), &VoxelBody3D::commit_mesh_arrays);
	ClassDB::bind_method(D_METHOD("is_async_generation_ready"), &VoxelBody3D::is_async_generation_ready);
	ClassDB::bind_method(D_METHOD("is_async_generation_busy"), &VoxelBody3D::is_async_generation_busy);
	ClassDB::bind_method(D_METHOD("raycast_voxel", "world_origin", "world_dir", "max_dist"), &VoxelBody3D::raycast_voxel);
	ClassDB::bind_method(D_METHOD("rebuild_mesh"), &VoxelBody3D::rebuild_mesh);
	ClassDB::bind_method(D_METHOD("get_voxel_ids_buffer"), &VoxelBody3D::get_voxel_ids_buffer);
	ClassDB::bind_method(D_METHOD("recalculate_mass_and_center"), &VoxelBody3D::recalculate_mass_and_center);
	ClassDB::bind_method(D_METHOD("apply_impact_damage", "hit_pos", "contact_radius", "attacker_pixel_id", "impact_speed", "attacker_mass_pm", "k_forma", "damage_scale", "light_level"), &VoxelBody3D::apply_impact_damage);
	ClassDB::bind_method(D_METHOD("update_kint_timer", "delta"), &VoxelBody3D::update_kint_timer);
	ClassDB::bind_method(D_METHOD("check_and_extract_disconnected_bodies"), &VoxelBody3D::check_and_extract_disconnected_bodies);
	ClassDB::bind_method(D_METHOD("get_total_mass_pm"), &VoxelBody3D::get_total_mass_pm);
	ClassDB::bind_method(D_METHOD("get_total_mass_kg"), &VoxelBody3D::get_total_mass_kg);
	ClassDB::bind_method(D_METHOD("get_center_of_mass"), &VoxelBody3D::get_center_of_mass);
	ClassDB::bind_method(D_METHOD("get_grid_size"), &VoxelBody3D::get_grid_size);
}
