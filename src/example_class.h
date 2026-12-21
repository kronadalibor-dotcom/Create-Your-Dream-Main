#ifndef CYD_VOXEL_ENGINE_H
#define CYD_VOXEL_ENGINE_H

#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/utility_functions.hpp>
#include <cstdint>
#include <vector>
#include <atomic>
#include <mutex>

namespace godot {

struct PixelProperties {
	uint8_t id; const char* name; uint8_t tier;
	int32_t ak_threshold, max_durability, hardness, elasticity, bounciness;
	int32_t mass_pm, gap_resistance, ap_max, thermal_cond, ignition_point;
	int32_t melting_point, boiling_point, acoustic_vib, electric_cond, slipperiness;
	float r, g, b;
};

class PixelDatabase : public Object {
	GDCLASS(PixelDatabase, Object)
private:
	static PixelProperties pixels[131];
	static bool initialized;
protected:
	static void _bind_methods();
public:
	PixelDatabase();
	~PixelDatabase();
	static void init_database();
	static const PixelProperties& get_pixel_fast(uint8_t p_id);
	Dictionary get_pixel_info(int p_id) const;
	int get_pixel_ak(int p_id) const;
	int get_pixel_durability(int p_id) const;
	int get_pixel_hardness(int p_id) const;
	int get_pixel_mass_pm(int p_id) const;
	int get_pixel_slipperiness(int p_id) const;
	Color get_pixel_color(int p_id) const;
	PackedByteArray get_gpu_material_buffer() const;
};

class VoxelBody3D : public MeshInstance3D {
	GDCLASS(VoxelBody3D, MeshInstance3D)
private:
	static std::atomic<int> built_tree_archetypes_count;
	int size_x, size_y, size_z, max_filled_y;
	int min_terrain_y, max_terrain_y, min_mined_y;
	int high_min_x, high_max_x, high_min_z, high_max_z;
	int chunk_gx_origin, chunk_gz_origin, cached_world_seed;
	bool is_terrain_chunk, is_sleeping, ores_generated, is_static_body;
	float voxel_scale, kint_stored_damage, kint_timer;
	PackedByteArray voxel_ids;
	PackedInt32Array voxel_durability, voxel_heat, pending_indices;
	PackedVector3Array pending_vertices, pending_normals;
	PackedVector2Array pending_uvs;
	PackedColorArray pending_colors;
	std::atomic<bool> async_generation_busy;
	std::atomic<bool> async_generation_ready;
	int64_t total_mass_pm;
	Vector3 center_of_mass;
	Ref<ArrayMesh> voxel_mesh;
	Ref<StandardMaterial3D> voxel_material;

	inline int get_index(int x, int y, int z) const { return x + size_x * (y + size_y * z); }
	inline bool is_valid_coord(int x, int y, int z) const {
		return (x >= 0 && x < size_x && y >= 0 && y < size_y && z >= 0 && z < size_z);
	}
	inline bool is_solid_voxel_fast(const uint8_t* ids_r, int x, int y, int z) const {
		if (!is_valid_coord(x, y, z)) return false;
		uint8_t pid = ids_r[get_index(x, y, z)];
		return (pid != 0 && pid != 52 && pid != 54 && pid != 55);
	}
	inline Vector3 get_world_origin_safe() const {
		return is_inside_tree() ? get_global_position() : get_position();
	}
	void ensure_render_resources();
	void initialize_grid_internal(int p_x, int p_y, int p_z, float p_voxel_scale, bool touch_node_flags);
	void generate_biome1_voxels_internal(int chunk_x, int chunk_z, int world_seed);
	static void build_single_tree_archetype(int archetype_idx);
	void stamp_cached_tree_in_sector(int gx_min, int gz_min, int tree_gx, int tree_gz, int tree_base_y, int arch_id);
protected:
	static void _bind_methods();
public:
	VoxelBody3D();
	~VoxelBody3D();
	void initialize_grid(int p_x, int p_y, int p_z, float p_voxel_scale = 0.1f);
	void wake_up();
	void sleep_sector();
	bool is_sector_sleeping() const { return is_sleeping; }
	int build_next_tree_archetype();
	int ensure_tree_archetypes(int target_count);
	int get_built_tree_archetypes_count() const { return built_tree_archetypes_count.load(std::memory_order_acquire); }
	void refresh_tree_archetype_mesh() {}
	void fill_block(int p_pixel_id);
	void fill_box(Vector3i p_min, Vector3i p_max, int p_pixel_id);
	void set_voxel(int x, int y, int z, int p_pixel_id);
	int get_voxel(int x, int y, int z) const;
	int get_voxel_durability(int x, int y, int z) const;
	int get_surface_y(int x, int z) const;
	bool check_cylinder_collision(Vector3 world_feet_pos, float radius, float height) const;
	float get_ground_y_near(float world_x, float current_feet_y, float world_z) const;

	bool check_obb_collision_v3(Vector3 box_center, Basis box_basis, Vector3 half_ext, float min_world_y = -9999.0f, float skin = 0.0006f) const;
	Vector3 compute_obb_pushout_v3(Vector3 box_center, Basis box_basis, Vector3 half_ext, float min_world_y = -9999.0f, float skin = 0.0006f, bool horizontal_only = false) const;
	Dictionary resolve_debris_voxels_world_v3(Vector3 piv_pos, Basis piv_basis, Vector3 half_ext, float frag_scale, PackedInt32Array local_voxels_packed, float skin = 0.0006f) const;
	PackedInt32Array extract_surface_voxels_packed() const;
	Dictionary resolve_cylinder_vs_body_v3(Vector3 cyl_feet_pos, float cyl_radius, float cyl_height, Vector3 body_pos, Basis body_basis, Vector3 body_he) const;
	bool check_point_in_body_v3(Vector3 world_pt, Vector3 body_pos, Basis body_basis, Vector3 body_he) const;
	float probe_body_floor_y_v3(float wx, float max_y, float wz, Vector3 body_pos, Basis body_basis, Vector3 body_he) const;
	static Dictionary resolve_body_pair_v3(Vector3 pos1, Basis b1, Vector3 he1, float fs1, Object* body1_obj, PackedInt32Array surf1_packed, Vector3 pos2, Basis b2, Vector3 he2, float fs2, Object* body2_obj, PackedInt32Array surf2_packed, float skin = 0.0006f);
	static float compute_hand_surface_offset_v3(Basis piv_basis, Vector3 half_ext, float frag_scale, PackedInt32Array local_voxels_packed, Vector3 hand_dir, float skin = 0.0006f);
	static Dictionary resolve_debris_pair_v3(Vector3 pos1, Basis b1, Vector3 he1, float fs1, PackedInt32Array vox1_packed, Vector3 pos2, Basis b2, Vector3 he2, float fs2, PackedInt32Array vox2_packed, float skin = 0.0006f);
	static Dictionary analyze_debris_body_v3(PackedInt32Array local_voxels_packed, Vector3i grid_size, float frag_scale, Vector3 half_ext);
	static Dictionary evaluate_ground_balance_v3(Basis b, Vector3 he, Dictionary phys_data);
	Dictionary evaluate_real_support_and_balance_v3(Vector3 piv_pos, Basis piv_basis, Vector3 half_ext, float frag_scale, PackedInt32Array local_voxels_packed, Dictionary phys_data) const;
	static Dictionary evaluate_support_points_balance_v3(Vector3 piv_pos, Basis piv_basis, Vector3 com_local, float mass_kg, PackedVector3Array support_pts);
	Dictionary mine_crater_v3(Vector3 world_hit_pos, int radius_lim, int radius_sq, float base_damage, int max_destroy_voxels = 14, bool allow_tree_core = false, bool defer_rebuild = false);
	Dictionary evaluate_and_extract_tree_collapse_v3(Vector3 world_hit_pos);
	Dictionary evaluate_structure_stress_v3(Vector3 world_hit_pos, int mode_hint = 0);
	Dictionary extract_structure_from_cut_v3(Vector3 world_hit_pos, int cut_gy, bool is_tree, Vector3 cut_normal = Vector3(0, 1, 0));
	Dictionary raycast_body_voxel_v3(Vector3 world_origin, Vector3 world_dir, float max_dist, Vector3 body_pos, Basis body_basis, Vector3 body_he) const;

	void generate_biome1_sector(int chunk_x, int chunk_z, int world_seed);
	void generate_biome1_sector_async(int chunk_x, int chunk_z, int world_seed);
	void set_world_seed(int world_seed) { cached_world_seed = world_seed; }
	void generate_distant_horizon_mesh(float center_wx, float center_wz, float inner_radius);
	void generate_distant_horizon_mesh_async(float center_wx, float center_wz, float inner_radius);
	void build_mesh_arrays();
	void commit_mesh_arrays();
	bool is_async_generation_ready() const { return async_generation_ready.load(std::memory_order_acquire); }
	bool is_async_generation_busy() const { return async_generation_busy.load(std::memory_order_acquire); }
	Dictionary raycast_voxel(Vector3 world_origin, Vector3 world_dir, float max_dist) const;
	void rebuild_mesh();
	PackedByteArray get_voxel_ids_buffer() const;
	void recalculate_mass_and_center();
	Dictionary apply_impact_damage(Vector3i hit_pos, int contact_radius, int attacker_pixel_id, float impact_speed, float attacker_mass_pm, float k_forma, float damage_scale, int light_level);
	Dictionary update_kint_timer(float delta);
	Array check_and_extract_disconnected_bodies();
	int64_t get_total_mass_pm() const { return total_mass_pm; }
	float get_total_mass_kg() const { return (float)total_mass_pm * 0.5f; }
	Vector3 get_center_of_mass() const { return center_of_mass; }
	Vector3i get_grid_size() const { return Vector3i(size_x, size_y, size_z); }
};

} // namespace godot

#endif // CYD_VOXEL_ENGINE_H
