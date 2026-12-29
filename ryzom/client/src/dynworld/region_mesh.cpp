// DynWorld
// Copyright (C) 2014 Kishan Grimout <kishan.grimout@gmail.com>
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

#include "region_mesh.h"

#include "nel/3d/tile_bank.h"

#include "game_share/dynworld/map_sector.h"
#include "game_share/dynworld/material_library.h"

#include <atomic>
#include <mutex>
#include <vector>


using namespace NL3D;
using namespace NLMISC;

void CRegionSubMesh::getMappedIndices(uint* sourceIndex, uint* destIndices) const
{
	destIndices[0] = InvalidIndex;
	destIndices[1] = InvalidIndex;
	destIndices[2] = InvalidIndex;

	for (uint i = 0; i < m_indicesMapping.size(); ++i)
	{
		if (m_indicesMapping[i] == sourceIndex[0])
			destIndices[0] = i;
		else if (m_indicesMapping[i] == sourceIndex[1])
			destIndices[1] = i;
		else if (m_indicesMapping[i] == sourceIndex[2])
			destIndices[2] = i;
	}
}

void CRegionSubMesh::reserve(uint verticesCount, uint indicesCount, Voxel::BiomeType biome, Voxel::MaterialType materialType)
{
	m_vertices.clear();
	m_vertices.reserve(verticesCount);

	m_indices.clear();
	m_indices.reserve(indicesCount);

	m_indicesMapping.clear();
	m_indicesMapping.reserve(indicesCount);

	m_materialBiome = biome;
	m_materialType = materialType;

	// Overwritten by bindRegionMeshTexture once textures are bound.
	m_variationIndex = -1.f;
	m_repeatFactor = 1.f;
}

void CRegionSubMesh::addTriangle(uint* sourceIndices, const TDecodedVertex** vertices)
{
	uint destIndices[3];
	getMappedIndices(sourceIndices, destIndices);

	// build the submesh triangle
	for (uint i = 0; i < 3; ++i)
	{
		// check if mapping already exists
		if (destIndices[i] == CRegionSubMesh::InvalidIndex)
		{
			destIndices[i] = m_indicesMapping.size();
			m_indicesMapping.push_back(sourceIndices[i]);
			m_vertices.push_back(vertices[i]);
		}

		// add submesh new index
		m_indices.push_back(destIndices[i]);
	}
}

namespace
{
	// Defensive: a terrain triangle must only carry Raw materials because
	// Voxel::getMaterial()/getMaterialAndBiome() assert it. The extractor's
	// material blend already filters Liquid (and initMesh normalizes every
	// triangle material), so this should be unreachable; substitute the
	// biome's default soil instead of aborting a debug client (or reading a
	// garbage material in release) if a stray non-Raw vertex ever shows up.
	Voxel asTerrainMaterial(Voxel voxel)
	{
		if (voxel.getType() == Voxel::Raw)
			return voxel;

		static std::atomic<bool> warnedOnce(false);
		if (!warnedOnce.exchange(true))
		{
			nlwarning("CRegionMesh: non-Raw triangle material (type %u); "
				"substituting the biome default soil", (uint)voxel.getType());
		}

		Voxel::BiomeType biome = voxel.getBiome();
		if (biome > Voxel::MaxBiome)
			biome = Voxel::GenericBiome;

		const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(biome);
		Voxel result;
		result.setType(Voxel::Raw);
		result.setBiome(biome);
		result.setMaterial(static_cast<Voxel::MaterialType>(
			envDef != NULL ? envDef->getDefaultSoilId() : 0));
		result.setDensity(Voxel::MaxDensity);
		return result;
	}
}

void CRegionSubMesh::bindBuffers()
{
	if (m_vertices.empty())
		return;

	m_vb.addValueEx(NL3D::CVertexBuffer::Position, NL3D::CVertexBuffer::Float3);
	m_vb.addValueEx(NL3D::CVertexBuffer::Normal, NL3D::CVertexBuffer::Float3);
	// Empty (alias Tangent) .x = per-vertex alpha, .y = variation index
	// (debug staging for the FP variation-index view; defaults to -1 until
	// bindRegionMeshTexture overwrites it), .z = per-submesh repeat factor
	// (TextureDensity / tilePixels; defaults to 1.0 until bound). Float3.
	m_vb.addValueEx(NL3D::CVertexBuffer::Empty, NL3D::CVertexBuffer::Float3);
	m_vb.initEx();

	m_vb.setNumVertices(m_vertices.size());

	{
		NL3D::CVertexBufferReadWrite vba;
		m_vb.lock(vba);
		for (uint i = 0; i < m_vertices.size(); ++i)
		{
			vba.setValueFloat3Ex(NL3D::CVertexBuffer::Position, i, *(const NLMISC::CVector*)&(m_vertices[i]->position));
			vba.setValueFloat3Ex(NL3D::CVertexBuffer::Normal, i, *(const NLMISC::CVector*)&(m_vertices[i]->normal));

			// A vertex is always part of a terrain triangle here: read the
			// normalized (Raw) material, never the raw decoded data, which
			// may still carry a Liquid/Air corner from an LOD volume.
			const Voxel vertexMaterial = asTerrainMaterial(m_vertices[i]->data);

			float alpha;
			if (vertexMaterial.getBiome() == m_materialBiome)
				alpha = (vertexMaterial.getMaterial() >= m_materialType) ? 1.f : 0.f;
			else
				alpha = (vertexMaterial.getBiome() >= m_materialBiome) ? 1.f : 0.f;

			vba.setValueFloat3Ex(NL3D::CVertexBuffer::Empty, i, alpha, -1.f, 1.f);
		}
	}

	//Now we can set to active our vertex buffer
	m_ib.setNumIndexes(m_indices.size());
	{
		CIndexBufferReadWrite iba1;
		m_ib.lock(iba1);

		//With vertex we can now make some triangles for cube
		for (uint i = 0; i < m_indices.size(); i += 3)
		{
			iba1.setTri(i, m_indices[i], m_indices[i + 1], m_indices[i + 2]);
		}
	}

	m_vertices.clear();
	m_indices.clear();
	m_indicesMapping.clear();
}

uint CRegionMesh::s_getSubMeshIndex(Voxel voxel)
{
	uint maxMatCount = CMaterialLibrary::instance().getMaxMaterialId() + 1;
	return voxel.getBiome() * maxMatCount + voxel.getMaterial();
}

uint CRegionMesh::s_variationGroups = 32;
// 32 (not the historical 16): the slot cap must cover the MERGED pick pool
// of a texture set (all cfg base names of a biome concatenated, in cfg
// order), e.g. the Desert SawDust family holds ~25 distinct 256px tiles
// across f-desert + f-desertalternatif -- with the old 16 cap only the
// first base name's bank-ordered head would ever render. The
// dyn_texturevariations knob shares the same 32 max.
// Variation cell side override, in lod-0 voxel units. 0 = automatic: the
// cell side is the smallest integer multiple of the bound 256px-domain
// texture repeat (256 / TextureDensity) that is at least 1 m, so cell
// borders always coincide with the texture tile grid at any density (no
// mid-occurrence cuts at patch boundaries). 128px single-tile fallbacks
// repeat twice as fast, so the same cell is also a whole number of their
// periods. Manual override (dyn_texturevariations <groups> <cellVoxels>)
// wins when non-zero.
uint CRegionMesh::s_variationCellVoxelsOverride = 0;
float CRegionMesh::s_textureDensityOverride = 0.f;

float CRegionMesh::textureDensityForBiome(Voxel::BiomeType biome)
{
	if (s_textureDensityOverride > 0.f)
		return s_textureDensityOverride;
	const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(biome);
	const float density = envDef != NULL ? envDef->getTextureDensity() : CEnvironmentDefinition::DefaultTextureDensity;
	return density > 0.f ? density : CEnvironmentDefinition::DefaultTextureDensity;
}

float CRegionMesh::variationCellMetersForBiome(Voxel::BiomeType biome)
{
	const float voxelSize0 = CSectorLod::getVoxelSize(0);
	if (s_variationCellVoxelsOverride > 0)
		return (float)s_variationCellVoxelsOverride * voxelSize0;

	const float density = textureDensityForBiome(biome);
	const float repeatMeters = 256.f / density;
	if (!(repeatMeters > 0.f))
		return 2.f * voxelSize0;

	// Keep the historical minimum cell side (1 m at the default 0.5 m lod0
	// voxel) and pick the smallest integer number of texture periods above
	// it: 256px tiles and the 128px 2x2 atlas both have a 256px repeat domain.
	const float minCellMeters = 2.f * voxelSize0;
	float periods = ceilf(minCellMeters / repeatMeters - 1e-4f);
	if (periods < 1.f)
		periods = 1.f;
	return periods * repeatMeters;
}

namespace
{
	// Quantized variation cell (in world meters) of a triangle's centroid.
	// The quantization sample is the RAW centroid: NO noise displacement.
	// History (removed 2026-11-22): the cell-quantization used to sample a
	// value-noise-jittered position (~40% of a cell) for organic boundaries —
	// but the fragment stage's diffuse UVs are world-aligned with a repeating
	// texture, so jittered cell borders cut the texture pattern mid-occurrence
	// ("cut" repeats, saw-shaped patch contours). With the cell side set to
	// a whole number of texture repeats and raw grid-aligned quantization,
	// cell borders coincide with the texture tile grid: every cell shows
	// complete texture occurrences. cellMeters is lod-independent and the
	// quantization world-space, so the same world area yields the same cell
	// at every lod.
	void variationCellOf(const TDecodedVertex* const* triVertices, uint meshLod,
		const NLMISC::CVectorI& worldOrigin, float cellMeters, sint32 (&cell)[3])
	{
		const float scale = CSectorLod::getVoxelSize(meshLod) * pow(2.f, (float)meshLod);
		float world[3];
		for (uint i = 0; i < 3; ++i)
			world[i] = 0.f;
		for (uint i = 0; i < 3; ++i)
		{
			const NLMISC::CVector& pos = ToNeLVectorF(triVertices[i]->position);
			world[0] += pos.x;
			world[1] += pos.y;
			world[2] += pos.z;
		}
		const float inv3 = 1.f / 3.f;
		const float cx = worldOrigin.x + world[0] * inv3 * scale;
		const float cy = worldOrigin.y + world[1] * inv3 * scale;
		const float cz = worldOrigin.z + world[2] * inv3 * scale;

		cell[0] = (sint32)floorf(cx / cellMeters);
		cell[1] = (sint32)floorf(cy / cellMeters);
		cell[2] = (sint32)floorf(cz / cellMeters);
	}

	// Slot fields of a variation cell: z-free 2D table for flat surfaces,
	// 3D table for walls, structureless hash as the floor. One table per
	// slot count (W = min(family groupCount, family variant count)), built
	// on demand exactly once and immutable afterwards, so the concurrent
	// carve threads of the deferred-command manager need no locking.
	//
	// History: the slot used to come from a sheared lattice, randomized
	// per 8x8x8-cell region. Its linear structure rendered as a readable
	// argyle of diamond motifs with same-slot diagonal chains (its short
	// exact-zero lattice vectors), and its z term drew smooth
	// contour-following seams at every 1 m z-cell boundary on sloped
	// terrain; at small slot counts it rendered as a regular woven
	// checkerboard on cliff walls. All periodic constructions are retired
	// for good -- the runtime artifact record is in
	// docs/DynLandscapeTextureVariations.md.
	// Structureless integer hash of a cell (no sheared lattice, no regions):
	// the last-resort slot selector for slot counts too small to host any
	// proper random arrangement. Neighboring cells collide with probability
	// ~1/W (pigeonhole), scattered uniformly -- no readable pattern, no
	// domain contour lines, unlike the lattices it replaces.
	uint32 variationCellHash(sint32 x, sint32 y, sint32 z)
	{
		uint32 h = (uint32)x * 73856093u;
		h ^= (uint32)y * 19349663u;
		h ^= (uint32)z * 83492791u;
		h ^= h >> 16;
		h *= 0x7feb352du;
		h ^= h >> 15;
		h *= 0x846ca68bu;
		h ^= h >> 16;
		return h;
	}

	// --- Random torus tables for the regular slot counts ------------------
	//
	// FLAT surfaces (all of the walkable terrain): a z-FREE 2D table
	// T2D[x mod 64][y mod 64] (8-neighborhood proper, wraparound included).
	// 3D tables are ruled out for slopes: T[x][y][zcell] re-slices into
	// z-domains bounded by 1 m height contours, and the eye segments those
	// domains even in a fully random arrangement -- the user confirmed
	// contour lines wandering over hills/valleys on the pure-3D build
	// (2026-11-22). A z-free field is a single coherent mosaic: no domain
	// boundaries are even representable.
	//
	// STEEP triangles (walls): the 3D table, where the vertical dimension
	// is wanted (anti-banding of world-aligned 1 m texture repeats on
	// cliff faces). Full 26-neighborhood proper for W >= 12; for W = 8..11
	// the solver runs a fallback neighborhood without the pure corner
	// diagonals (18) -- the 26-neighborhood's 2x2x2 blocks are 8-cliques,
	// which pins W < 8 to periodic patterns, and empirically stalls the
	// solver below ~12. Below W = 8 (or any solver failure) both regimes
	// degrade to the structureless cell hash. NO lattice fallback:
	// sheared lattices produced the readable argyle, the woven
	// period-2/3 checkerboard on small-pool walls and the contour lines
	// (user artifacts 2026-11-22; record in
	// docs/DynLandscapeTextureVariations.md).
	//
	// All tables fully deterministic (fixed LCG seeds, salted per slot
	// count / neighborhood / attempt), built exactly once (per-W
	// std::call_once, see variationTorusTableX), immutable afterwards:
	// the concurrent carve threads of the deferred-command manager read
	// without locking.
	bool buildVariationTorusTable3D(uint slotCount, std::vector<uint8>& table)
	{
		const uint tableSide = 32;
		const uint entryCount = tableSide * tableSide * tableSide;
		table.assign(entryCount, 0);

		for (uint variant = 0; variant < 2; ++variant)
		{
			const bool withCorners = (variant == 0);
			for (uint attempt = 0; attempt < 2; ++attempt)
			{
				// Deterministic LCG (Numerical Recipes constants). Seeded
				// per slot count / neighborhood variant / attempt so the
				// arrangements decorrelate; rebuilt identically every run.
				uint32 rngState = 0x9e3779b9u ^ (slotCount * 2654435761u) ^ (variant * 0x2545F491u) ^ (attempt * 0x9E3779B9u);
				const auto rnd = [&rngState]() -> uint32
				{
					rngState = rngState * 1664525u + 1013904223u;
					return rngState >> 16;
				};

				// Seed: the proper 2x2x2 block pattern carrying a RANDOM
				// permutation of the 8 palette values in every block
				// (proper inside every block, so only block-boundary pairs
				// start conflicted -- a much easier min-conflicts start
				// than raw noise).
				const auto corner = [](sint32 x, sint32 y, sint32 z) -> uint
				{
					return (uint)((x & 1) + 2 * (y & 1) + 4 * (z & 1));
				};
				for (uint z = 0; z < tableSide; z += 2)
				{
					for (uint y = 0; y < tableSide; y += 2)
					{
						for (uint x = 0; x < tableSide; x += 2)
						{
							uint perm[8];
							for (uint i = 0; i < 8; ++i)
								perm[i] = i;
							for (uint i = 7; i > 0; --i)
							{
								const uint j = rnd() % (i + 1);
								const uint tmp = perm[i];
								perm[i] = perm[j];
								perm[j] = tmp;
							}
							for (sint dz = 0; dz < 2; ++dz)
							{
								for (sint dy = 0; dy < 2; ++dy)
								{
									for (sint dx = 0; dx < 2; ++dx)
									{
										const uint entry = ((z + dz) * tableSide + (y + dy)) * tableSide + (x + dx);
										table[entry] = (uint8)(perm[corner(x + dx, y + dy, z + dz)] % slotCount);
									}
								}
							}
						}
					}
				}

				// Min-conflicts repair with a small random-walk escape rate
				// (classic min-conflicts randomization; lets the solver
				// leave local minima on tight slot counts).
				const auto neighborEqual = [&table, tableSide, withCorners](uint z, uint y, uint x, uint8 v) -> bool
				{
					for (sint dz = -1; dz <= 1; ++dz)
					{
						for (sint dy = -1; dy <= 1; ++dy)
						{
							for (sint dx = -1; dx <= 1; ++dx)
							{
								if (dx == 0 && dy == 0 && dz == 0)
									continue;
								if (!withCorners && dx != 0 && dy != 0 && dz != 0)
									continue;
								const uint nx = (x + dx + tableSide) & (tableSide - 1);
								const uint ny = (y + dy + tableSide) & (tableSide - 1);
								const uint nz = (z + dz + tableSide) & (tableSide - 1);
								if (table[(nz * tableSide + ny) * tableSide + nx] == v)
									return true;
							}
						}
					}
					return false;
				};
				const auto neighborConflictCount = [&table, slotCount, tableSide, withCorners](uint z, uint y, uint x, uint8 v) -> uint
				{
					uint conflicts = 0;
					for (sint dz = -1; dz <= 1; ++dz)
					{
						for (sint dy = -1; dy <= 1; ++dy)
						{
							for (sint dx = -1; dx <= 1; ++dx)
							{
								if (dx == 0 && dy == 0 && dz == 0)
									continue;
								if (!withCorners && dx != 0 && dy != 0 && dz != 0)
									continue;
								const uint nx = (x + dx + tableSide) & (tableSide - 1);
								const uint ny = (y + dy + tableSide) & (tableSide - 1);
								const uint nz = (z + dz + tableSide) & (tableSide - 1);
								if (table[(nz * tableSide + ny) * tableSide + nx] == v)
									++conflicts;
							}
						}
					}
					return conflicts;
				};

				bool solved = false;
				for (uint pass = 0; pass < 80 && !solved; ++pass)
				{
					uint conflictedCells = 0;
					for (uint z = 0; z < tableSide; ++z)
					{
						for (uint y = 0; y < tableSide; ++y)
						{
							for (uint x = 0; x < tableSide; ++x)
							{
								const uint entry = (z * tableSide + y) * tableSide + x;
								const uint8 v = table[entry];
								if (neighborConflictCount(z, y, x, v) > 0)
								{
									++conflictedCells;
									if (rnd() < 9830u) // ~15% random-walk escape
									{
										table[entry] = (uint8)(rnd() % slotCount);
										continue;
									}
									uint8 best = v;
									uint bestConflicts = 0xFFFFFFFFu;
									uint32 bestKey = 0;
									for (uint candidate = 0; candidate < slotCount; ++candidate)
									{
										table[entry] = (uint8)candidate;
										const uint conflicts = neighborConflictCount(z, y, x, (uint8)candidate);
										const uint32 key = rnd();
										if (conflicts < bestConflicts || (conflicts == bestConflicts && key < bestKey))
										{
											best = (uint8)candidate;
											bestConflicts = conflicts;
											bestKey = key;
										}
									}
									table[entry] = best;
								}
							}
						}
					}
					if (conflictedCells == 0)
						solved = true;
				}
				if (solved)
				{
					// Verify: one clean scan with the same neighborhood.
					bool clean = true;
					for (uint z = 0; z < tableSide && clean; ++z)
					{
						for (uint y = 0; y < tableSide && clean; ++y)
						{
							for (uint x = 0; x < tableSide && clean; ++x)
								clean = !neighborEqual(z, y, x, table[(z * tableSide + y) * tableSide + x]);
						}
					}
					if (clean)
						return true;
				}
			}
		}
		// Both neighborhoods failed: caller degrades to the cell hash.
		return false;
	}

	bool buildVariationTorusTable2D(uint slotCount, std::vector<uint8>& table)
	{
		const uint tableSide = 64;
		const uint entryCount = tableSide * tableSide;
		table.assign(entryCount, 0);

		for (uint attempt = 0; attempt < 2; ++attempt)
		{
			uint32 rngState = 0x9e3779b9u ^ (slotCount * 2654435761u) ^ (attempt * 0x2545F491u);
			const auto rnd = [&rngState]() -> uint32
			{
				rngState = rngState * 1664525u + 1013904223u;
				return rngState >> 16;
			};

			// Seed: proper 2x2 block pattern (the 2x2 block is a 4-clique of
			// the 8-neighborhood), random palette permutation per block.
			const auto corner = [](sint32 x, sint32 y) -> uint
			{
				return (uint)((x & 1) + 2 * (y & 1));
			};
			for (uint y = 0; y < tableSide; y += 2)
			{
				for (uint x = 0; x < tableSide; x += 2)
				{
					uint perm[4];
					for (uint i = 0; i < 4; ++i)
						perm[i] = i;
					for (uint i = 3; i > 0; --i)
					{
						const uint j = rnd() % (i + 1);
						const uint tmp = perm[i];
						perm[i] = perm[j];
						perm[j] = tmp;
					}
					table[y * tableSide + x] = (uint8)(perm[corner(x, y)] % slotCount);
					table[y * tableSide + x + 1] = (uint8)(perm[corner(x + 1, y)] % slotCount);
					table[(y + 1) * tableSide + x] = (uint8)(perm[corner(x, y + 1)] % slotCount);
					table[(y + 1) * tableSide + x + 1] = (uint8)(perm[corner(x + 1, y + 1)] % slotCount);
				}
			}

			const auto neighborConflictCount = [&table, slotCount, tableSide](uint y, uint x, uint8 v) -> uint
			{
				uint conflicts = 0;
				for (sint dy = -1; dy <= 1; ++dy)
				{
					for (sint dx = -1; dx <= 1; ++dx)
					{
						if (dx == 0 && dy == 0)
							continue;
						const uint nx = (x + dx + tableSide) & (tableSide - 1);
						const uint ny = (y + dy + tableSide) & (tableSide - 1);
						if (table[ny * tableSide + nx] == v)
							++conflicts;
					}
				}
				return conflicts;
			};

			bool solved = false;
			for (uint pass = 0; pass < 80 && !solved; ++pass)
			{
				uint conflictedCells = 0;
				for (uint y = 0; y < tableSide; ++y)
				{
					for (uint x = 0; x < tableSide; ++x)
					{
						const uint entry = y * tableSide + x;
						const uint8 v = table[entry];
						if (neighborConflictCount(y, x, v) > 0)
						{
							++conflictedCells;
							if (rnd() < 9830u) // ~15% random-walk escape
							{
								table[entry] = (uint8)(rnd() % slotCount);
								continue;
							}
							uint8 best = v;
							uint bestConflicts = 0xFFFFFFFFu;
							uint32 bestKey = 0;
							for (uint candidate = 0; candidate < slotCount; ++candidate)
							{
								table[entry] = (uint8)candidate;
								const uint conflicts = neighborConflictCount(y, x, (uint8)candidate);
								const uint32 key = rnd();
								if (conflicts < bestConflicts || (conflicts == bestConflicts && key < bestKey))
								{
									best = (uint8)candidate;
									bestConflicts = conflicts;
									bestKey = key;
								}
							}
							table[entry] = best;
						}
					}
				}
				if (conflictedCells == 0)
					solved = true;
			}
			if (solved)
			{
				bool clean = true;
				for (uint y = 0; y < tableSide && clean; ++y)
				{
					for (uint x = 0; x < tableSide && clean; ++x)
					{
						if (neighborConflictCount(y, x, table[y * tableSide + x]) > 0)
							clean = false;
					}
				}
				if (clean)
					return true;
			}
		}
		return false;
	}

	// Per-slot-count torus tables, built on demand exactly once and
	// immutable afterwards: the concurrent carve threads of the
	// deferred-command manager read without locking. The containers are
	// allocated once (thread-safe static init) and never resized; each
	// flag builds exactly one table. Deliberately never freed
	// (destruction-order safe). A NULL pointer means the solver failed for
	// that slot count and the caller must use the cell hash.
	const std::vector<uint8>* variationTorusTable3D(uint slotCount)
	{
		nlassert(slotCount >= 2 && slotCount <= 64);
		static std::vector<std::vector<uint8>>* tables = new std::vector<std::vector<uint8>>(65);
		static std::vector<std::once_flag>* flags = new std::vector<std::once_flag>(65);
		std::vector<uint8>& table = (*tables)[slotCount];
		std::call_once((*flags)[slotCount], [&table, slotCount]()
		{
			std::vector<uint8> built;
			if (buildVariationTorusTable3D(slotCount, built))
				table.swap(built);
		});
		return table.empty() ? NULL : &table;
	}

	const std::vector<uint8>* variationTorusTable2D(uint slotCount)
	{
		nlassert(slotCount >= 2 && slotCount <= 64);
		static std::vector<std::vector<uint8>>* tables = new std::vector<std::vector<uint8>>(65);
		static std::vector<std::once_flag>* flags = new std::vector<std::once_flag>(65);
		std::vector<uint8>& table = (*tables)[slotCount];
		std::call_once((*flags)[slotCount], [&table, slotCount]()
		{
			std::vector<uint8> built;
			if (buildVariationTorusTable2D(slotCount, built))
				table.swap(built);
		});
		return table.empty() ? NULL : &table;
	}

	// Variation slot of a cell.
	//
	// steepSurface selects the field (the caller -- initMesh -- gates on
	// the triangle normal): near-horizontal surfaces use the z-free 2D
	// torus, so NO z-domain contour lines can appear anywhere on slopes;
	// near-vertical surfaces take the 3D torus, which stops cliff faces
	// from repeating the same world-aligned 1 m texture occurrence
	// vertically. The regimes meet at cliff lips only, where top and side
	// diffuse textures already differ by design. Slot counts below 8 (or
	// a solver failure) degrade to the structureless cell hash -- sheared
	// lattices are retired for good (argyle / woven walls / contour
	// lines). Corner-adjacency (pure (1,1,1) neighbors of the
	// 3D table) is the one property that cannot survive below W = 12;
	// everything else stays table-guaranteed.
	uint variationSlotOf(const sint32 (&cell)[3], uint slotCount, bool steepSurface)
	{
		if (slotCount <= 1)
			return 0;
		if (steepSurface)
		{
			if (slotCount >= 8)
			{
				const std::vector<uint8>* table = variationTorusTable3D(slotCount);
				if (table != NULL)
				{
					const uint tableSide = 32;
					// The mod arithmetic is exact on unsigned overflow:
					// (uint) casts of negative cell coords are still
					// x mod N in two's complement.
					const uint tx = (uint)cell[0] & (tableSide - 1);
					const uint ty = (uint)cell[1] & (tableSide - 1);
					const uint tz = (uint)cell[2] & (tableSide - 1);
					return (*table)[(tz * tableSide + ty) * tableSide + tx];
				}
			}
			return variationCellHash(cell[0], cell[1], cell[2]) % slotCount;
		}

		if (slotCount >= 8)
		{
			const std::vector<uint8>* table = variationTorusTable2D(slotCount);
			if (table != NULL)
			{
				const uint tableSide = 64;
				const uint tx = (uint)cell[0] & (tableSide - 1);
				const uint ty = (uint)cell[1] & (tableSide - 1);
				return (*table)[ty * tableSide + tx];
			}
		}
		return variationCellHash(cell[0], cell[1], 0) % slotCount;
	}
}

CRegionMesh::CRegionMesh()
	: m_displayFactor(1.f)
{

}

CRegionMesh::~CRegionMesh()
{
	uint submeshesCount = m_submeshes.size();
	for (uint i = 0; i < submeshesCount; ++i)
	{
		delete m_submeshes[i];
	}
}

void CRegionMesh::initMesh(const TDecodedMesh& decodedMesh, uint meshLod, const NLMISC::CVectorI& worldOrigin)
{
	uint maxEnvCount = CMaterialLibrary::instance().getMaxEnvironmentId() + 1;
	uint maxMatCount = CMaterialLibrary::instance().getMaxMaterialId() + 1;
	const uint groupCount = s_variationGroupCount(meshLod);
	m_submeshes.resize(maxEnvCount * maxMatCount * groupCount);

	const sint vecIndicesCount = decodedMesh.getNoOfIndices();
	const sint vecVerticesCount = decodedMesh.getNoOfVertices();

	// real variant count per (biome, material) family, memoized. The family
	// variation slot count is W = min(groupCount, variantCount): below
	// groupCount the unused slots merge away (one submesh fewer per family),
	// above it the extra pool entries stay unreachable (the submesh array
	// grants groupCount slots per family). Degrades to 1 while the material
	// library has nothing bound yet.
	//
	// Same-pool invariant: MUST count the SAME pool pickVariation draws from
	// (pickPool: 256px-preferred subset, full pool as fallback). History:
	// counting the 256-only subset here (a pre-pool-doubling leftover, fixed
	// 2026-11-22) then the full m_variations both produced collapsed folds —
	// the pool MUST be read through the exact same selector as pickVariation.
	std::vector<uint8> variantCounts(maxEnvCount * maxMatCount, 0);
	auto variantCountOf = [&variantCounts](Voxel mat) -> uint
	{
		const uint family = s_getSubMeshIndex(mat);
		uint8& count = variantCounts[family];
		if (count == 0)
		{
			count = 1;
			const CMaterialDefinition* matDef = CMaterialLibrary::instance().getMaterialDef(mat.getMaterial());
			const CMaterialTextureSet* textSet = (matDef != NULL) ? matDef->getTextureSet(mat.getBiome()) : NULL;
			if (textSet != NULL && !textSet->m_textures.empty())
			{
				const CMaterialTextureDef& def = textSet->m_textures[0];
				// Same-pool invariant: count the pool pickVariation draws
				// from (pickPool: 256px tiles preferred, full pool when the
				// family has no 256px tiles).
				const std::vector<uint16>& candidates = def.pickPool();
				if (!candidates.empty())
					count = candidates.size() > 255 ? 255 : (uint8)candidates.size();
			}
		}
		return count;
	};

	if (vecVerticesCount != 0)
	{
		m_bv.setCenter(ToNeLVectorF(decodedMesh.getVertex(0).position));
	}
	
	// reference vertices to their corresponding mapping
	uint sourceIndices[3];
	uint destIndices[3];
	Voxel matUsed[3];
	uint submeshIndices[3];
	const TDecodedVertex* triVertices[3];
	for (uint idx = 0; idx < vecIndicesCount; idx += 3)
	{
		// get the 3 indices of the triangle
		for (uint i = 0; i < 3; ++i)
			sourceIndices[i] = decodedMesh.getIndex(idx + i);

		// get the 3 indices of the triangle
		for (uint i = 0; i < 3; ++i)
		{
			triVertices[i] = &decodedMesh.getVertex(sourceIndices[i]);
			m_bv.extend(ToNeLVectorF(triVertices[i]->position));
		}

		// get the 3 materials of the triangle (never a non-Raw one: a Liquid
		// corner would assert in getMaterialAndBiome())
		for (uint i = 0; i < 3; ++i)
			matUsed[i] = asTerrainMaterial(decodedMesh.getVertex(sourceIndices[i]).data);

		for (uint i = 0; i < 3; ++i)
		{
			submeshIndices[i] = s_getSubMeshIndex(matUsed[i]) * groupCount;
		}

		// texture variation slot of the whole triangle (uniform so no slot
		// seam cuts through a shared-vertex triangle); groupCount==1 on far
		// lods collapses this to the plain material split. Each family's
		// slot count is W = min(groupCount, its variant count): the torus
		// table guarantees adjacent CELLS get different raw slots, and doing
		// the fixup in mod-W space (rather than folding an already-limited
		// slot afterwards, or folding without limit) keeps that adjacency
		// guarantee exactly at the count the family actually cycles through.
		// pickVariation(slot) then indexes the pool directly (slot < W <= V).
		// Cell side is per biome (env cfg TextureDensity may differ); reuse the
		// quantization when the corner materials share a biome, the common case.
		sint32 cells[3][3];
		for (uint i = 0; i < 3; ++i)
		{
			bool shared = false;
			for (uint j = 0; j < i; ++j)
			{
				if (matUsed[j].getBiome() == matUsed[i].getBiome())
				{
					for (uint k = 0; k < 3; ++k)
						cells[i][k] = cells[j][k];
					shared = true;
					break;
				}
			}
			if (!shared)
			{
				variationCellOf(triVertices, meshLod, worldOrigin,
					variationCellMetersForBiome(matUsed[i].getBiome()), cells[i]);
			}
		}

		// Surface steepness gates which slot field the triangle uses. On
		// near-horizontal surfaces (all of the walkable terrain) the
		// z-free 2D field rules out the z-domain contour lines entirely;
		// on near-vertical surfaces the 3D field keeps its vertical
		// anti-banding. The threshold (~45.6 deg) sits on cliff lips,
		// where top and side diffuse textures already differ by design.
		// Degenerate normals count as flat.
		const NLMISC::CVector& p0 = ToNeLVectorF(triVertices[0]->position);
		const NLMISC::CVector& p1 = ToNeLVectorF(triVertices[1]->position);
		const NLMISC::CVector& p2 = ToNeLVectorF(triVertices[2]->position);
		const NLMISC::CVector triNormal = (p1 - p0) ^ (p2 - p0);
		const float normalLen = triNormal.norm();
		const bool steepSurface = (normalLen < 1e-12f) ? false : (fabsf(triNormal.z) < 0.7f * normalLen);

		uint effGroup[3];
		for (uint i = 0; i < 3; ++i)
		{
			uint slotCount = variantCountOf(matUsed[i]);
			if (slotCount > groupCount)
				slotCount = groupCount;
			effGroup[i] = variationSlotOf(cells[i], slotCount, steepSurface);
		}

		// add triangle for the first material
		uint submeshIndex = submeshIndices[0] + effGroup[0];
		CRegionSubMesh* submesh = m_submeshes[submeshIndex];
		if (submesh == NULL)
		{
			submesh = m_submeshes[submeshIndex] = new CRegionSubMesh();
			submesh->reserve(vecVerticesCount, vecIndicesCount, matUsed[0].getBiome(), matUsed[0].getMaterial());
		}

		submesh->addTriangle(sourceIndices, triVertices);

		// do the same for second material if different
		if (matUsed[0].getMaterialAndBiome() != matUsed[1].getMaterialAndBiome())
		{
			submeshIndex = submeshIndices[1] + effGroup[1];
			submesh = m_submeshes[submeshIndex];
			if (submesh == NULL)
			{
				submesh = m_submeshes[submeshIndex] = new CRegionSubMesh();
				submesh->reserve(vecVerticesCount, vecIndicesCount, matUsed[1].getBiome(), matUsed[1].getMaterial());
			}

			submesh->addTriangle(sourceIndices, triVertices);
		}

		// do the same for third material if different
		if (matUsed[2].getMaterialAndBiome() != matUsed[0].getMaterialAndBiome() && matUsed[2].getMaterialAndBiome() != matUsed[1].getMaterialAndBiome())
		{
			submeshIndex = submeshIndices[2] + effGroup[2];
			submesh = m_submeshes[submeshIndex];
			if (submesh == NULL)
			{
				submesh = m_submeshes[submeshIndex] = new CRegionSubMesh();
				submesh->reserve(vecVerticesCount, vecIndicesCount, matUsed[2].getBiome(), matUsed[2].getMaterial());
			}

			submesh->addTriangle(sourceIndices, triVertices);
		}
	}

	// initialize vertex and index buffers
	const uint submeshesCount = m_submeshes.size();
	for (uint i = 0; i < submeshesCount; ++i)
	{
		CRegionSubMesh* submesh = m_submeshes[i];
		if (submesh != NULL)
		{
			submesh->bindBuffers();
		}
	}
}
