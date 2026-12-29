// DynWorld
// Copyright (C) 2026 Kishan Grimout <kishan.grimout@gmail.com>
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as
// published by the Free Software Foundation, either version 3 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.

// Microvegetation placement geometry for dyn world.
//
// Worker-side placement engine for the stock NeL microvegetation system
// reused on the dynworld voxel terrain. It walks a decoded marching-cubes
// mesh and clusters the plantable triangles into spatial buckets; the
// main-thread commit phase (dyn_landscape) resolves the tile-vegetable
// descriptors per (biome, material) and plants with
// CVegetable::generateGroup using each bucket as the generating "patch"
// (stock equivalent: CPatch::generateTileVegetable with a 16 m^2 tile).
//
// Invariants:
// - No NL3D call and no singleton/manager state inside computeVegetPlacements
//   (it reads only its arguments): safe to run on the mesh-extraction worker
//   thread. buildVegetSurfaceTable/buildSoftSoilTable are the exceptions and
//   must run on the main thread (they read the immutable-after-init
//   CMaterialLibrary).
// - Deterministic: identical (mesh, soil table, origin, scale) inputs produce
//   bit-identical placement sets, so re-plants after voxel edits do not
//   reshuffle vegetation on unchanged surface (edit regions only change the
//   buckets they touch).
// - Positions are produced in WORLD units (see computeVegetPlacements);
//   the decoded mesh carries sector-local voxel units.

#ifndef VEGETATION_PLACEMENT_HEADER
#define VEGETATION_PLACEMENT_HEADER

#include "game_share/dynworld/polyvox_defs.h"
#include "game_share/dynworld/environment_definition.h"

#include "nel/misc/vector.h"
#include "nel/misc/vector_2f.h"

#include <vector>

/// Bucket cell size in meters. Marching-cubes triangles are ~voxel scale
/// (~0.5 m edges, ~0.1 m^2), far below the stock 16 m^2 vegetable tile, so
/// per-triangle generateGroup would floor(density*area) to ~0 instances
/// almost everywhere. Triangles are therefore clustered into
/// ~4 m^2 cells, which is the planting granularity of generateGroup.
const float VegetBucketCellSize = 2.0f;

/// Voxel biome is a 3-bit field: at most 8 biome encodings (see Voxel::Biome).
const uint VegetMaxBiomeCount = 8;

/// Soil-table entry meaning "this biome hosts no plantable material".
const uint8 VegetNoSoil = 0xFF;

/// Maximum number of non-soil cliff materials captured in the surface table.
const uint VegetMaxCliffMaterialCount = 4;

/// Per-biome plantable surface table, built on the main thread from the
/// material library (CMaterialLibrary is main-thread-owned) and captured by
/// the mesh worker command as plain data.
struct CVegetSurfaceTable
{
	/// Default soil material id per biome (mapgen's DefaultSoil).
	uint8 SoilIds[VegetMaxBiomeCount];
	/// Default mud material id per biome (mapgen's underwater/shore Mud).
	uint8 MudIds[VegetMaxBiomeCount];
	/// Cliff-face materials (mapgen's exposed ground material, e.g. Wood).
	uint8 CliffMaterialIds[VegetMaxCliffMaterialCount];
	uint8 CliffMaterialCount;

	CVegetSurfaceTable()
		: CliffMaterialCount(0)
	{
		for (uint i = 0; i < VegetMaxBiomeCount; ++i)
		{
			SoilIds[i] = VegetNoSoil;
			MudIds[i] = VegetNoSoil;
		}
		for (uint i = 0; i < VegetMaxCliffMaterialCount; ++i)
			CliffMaterialIds[i] = VegetNoSoil;
	}
};

/// One plantable-surface bucket: the geometry data the commit phase needs to
/// plant with CVegetable::generateGroup (Center is the noise/density seed,
/// Area the density driver, the triangle list the UV-to-position mapping
/// surface). Triangles are stored in mesh-index order. Member triangle
/// CORNERS are pre-resolved to world units: the commit phase runs after the
/// decoded mesh is destroyed (only CRegionMesh survives extraction), so it
/// must not need the mesh/origin/scale context.
struct CVegetBucket
{
	/// Quantized cell center in world XY (z = 0). Commit-time noise seed for
	/// CVegetable::generateGroup ONLY — never a distance reference: the band
	/// walk must use SurfaceCenter
	NLMISC::CVector Center;
	/// Area-weighted centroid of the member triangle corners (real surface
	/// position). Used by the client band walk and as the sort-block center.
	NLMISC::CVector SurfaceCenter;
	/// Area-weighted average of the member triangle face normals (normalized).
	NLMISC::CVector Normal;
	/// Sum of the member triangle areas, in m^2. Equals sum(TriAreas).
	float Area;
	/// Additive feasibility bounds over the member triangles: ZMin/ZMax are
	/// the min/max corner world Z. Used to skip buckets that cannot overlap
	/// any cfg height rule, and to detect buckets straddling the water plane
	/// (stock IntersectWater emulation); instance filtering uses the exact
	/// resolved landing position.
	float ZMin = 0.f;
	float ZMax = 0.f;
	/// Member triangle areas, in mesh-index order (one per member triangle).
	std::vector<float> TriAreas;
	/// Member triangle corners in world space, 3 per member triangle (stride
	/// 3, same order as TriAreas).
	std::vector<NLMISC::CVector> TriCorners;
};

/// All plantable buckets of one (biome, material, surface category, water
/// state) surface. The category is the legacy desc-family split (steep /
/// flat); `Veget` rules replace the per-category species whitelist by
/// evaluating each resolved instance's root height against the water plane
/// (slope control stays with the stock desc angle modulation). UnderWater is
/// the stock CVegetable water state for the bucket's instances (true for
/// submerged facets, including submerged cliff faces).
struct CVegetSurfaceGroup
{
	Voxel::BiomeType Biome;
	Voxel::MaterialType Material;
	EVegetSurfaceCategory Category;
	bool UnderWater;
	/// Ordered by (cellX, cellY).
	std::vector<CVegetBucket> Buckets;
};

/// The complete placement geometry of one decoded mesh. Ordered by
/// (surface category, water state, biome, material); only filter-passing
/// groups are present.
struct CDynVegetPlacementSet
{
	std::vector<CVegetSurfaceGroup> Groups;

	void clear() { Groups.clear(); }
	bool empty() const { return Groups.empty(); }
};

/// Build the per-biome soft-soil table from the material library
/// environments: soilIds[biome] = the environment's default soil material id,
/// or VegetNoSoil when the biome id has no environment (mapgen's default-soil
/// rule, the D2 (a) filter). MAIN THREAD ONLY: reads CMaterialLibrary,
/// immutable after initialize().
void buildSoftSoilTable(uint8 (&soilIds)[VegetMaxBiomeCount]);

/// Build the full plantable surface table (default soil + mud per biome and
/// the cliff-face materials) from the material library. MAIN THREAD ONLY.
void buildVegetSurfaceTable(CVegetSurfaceTable& table);

/// Compute the placement geometry set of a decoded marching-cubes mesh.
/// A triangle is plantable iff all three corners share the same (biome,
/// material) pair, the voxel type is Raw, and the material is plantable for
/// the biome: the default soil or mud material (flat: split dry/submerged by
/// the facet centroid against DynWater::planeWorldZ(); steep: Falaise), or a
/// cliff material (Falaise when steep). All-3-corners rule: boundary facets
/// between soil and rock/water host no vegetation and cannot be double-planted.
/// \param mesh decoded mesh (sector-local voxel units, as extracted)
/// \param table per-biome surface table (see buildVegetSurfaceTable)
/// \param worldOrigin world position of the mesh origin (sector origin)
/// \param scale voxel size of the mesh LOD (mesh-local unit -> world meters)
/// \param out cleared and filled; WORKER-SAFE (pure data, no singletons)
void computeVegetPlacements(const TDecodedMesh& mesh, const CVegetSurfaceTable& table,
	const NLMISC::CVector& worldOrigin, float scale, CDynVegetPlacementSet& out);

/// Legacy soil-only overload (no mud/cliff materials). Kept for callers/tests
/// that only build the soft-soil table.
void computeVegetPlacements(const TDecodedMesh& mesh, const uint8 (&soilIds)[VegetMaxBiomeCount],
	const NLMISC::CVector& worldOrigin, float scale, CDynVegetPlacementSet& out);

/// Map one instance UV (from CVegetable::generateGroup, [0..1]^2) onto the
/// bucket's triangle surface: a deterministic hash of the UV pair selects a
/// member triangle area-proportionally, then the standard unit-square
/// barycentric fold positions the instance inside it. Deterministic given
/// (bucket, uv). \param outPos world position on the facet;
/// \param outNormal the landing triangle's face normal (orientation basis).
void vegetBucketResolvePosition(const CVegetBucket& bucket, const NLMISC::CVector2f& uv,
	NLMISC::CVector& outPos, NLMISC::CVector& outNormal);

/// True when the bucket's member triangles straddle the water plane
/// (ZMin < waterZ < ZMax). The client maps this to the stock
/// CVegetable::IntersectWater state: straddling buckets render their
/// instances without the ZSort distance fade, like stock tiles that
/// intersect a water shape (nel/src/3d/vegetable_manager.cpp).
bool vegetBucketStraddlesWaterPlane(const CVegetBucket& bucket, float waterZ);

#endif
