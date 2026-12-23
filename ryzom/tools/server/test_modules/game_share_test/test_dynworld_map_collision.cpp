#include <gtest/gtest.h>

#include <cmath>

#include <game_share/dynworld/map.h>

// Test suite for the CMapBase movement collision queries added for GitHub
// issue #2 (phases B1/B7 of docs/PLAYER_WALL_CLIFF_COLLISION_PLAN.md):
// isBlockingVoxel/isBlockingPosition, traceSegment (voxel DDA sweep),
// getGroundNormal (ground search + density-field gradient normal) and the
// iso-level helpers getGroundHeight/getBlockingTopHeight (threshold crossing
// of the marching-cubes density field, continuous ground, no quantization).
//
// Geometry conventions for the tests (voxel = 0.5 m, 2 voxels per meter):
// - ground slab: voxel z 0..2 filled with full-density Raw
// - vertical features: full columns (voxel z 0..63) at one voxel x
// - everything else remains Air
// Coordinates in the helper API are 'local sector' estimations; passing
// TLoadingSector::InvalidId lets the tests use plain world coordinates.

namespace {

	// PolyVox chunk construction asserts a non-null pager even though it is
	// only contacted on pageIn/pageOut; provide a no-op one (same pattern as
	// test_dynworld_map_cache.cpp)
	class CDummyPager : public TVolume::Pager
	{
	public:
		void pageIn(const TRegion &region, TVolume::Chunk *pChunk) override {}
		void pageOut(const TRegion &region, TVolume::Chunk *pChunk) override {}
	};

	const sint32 ChunkSide = TLoadingSector::SideSizeInVoxels; // 64
	const float VoxelWorld = TLoadingSector::VoxelSize; // 0.5 m
	const float InvVoxelWorld = TLoadingSector::InvVoxelSize; // 2 voxels per meter

	const sint32 GroundTopZ = 2; // ground slab voxels z 0..2

	// helper: a fully dense Raw voxel
	Voxel fullSolid()
	{
		Voxel voxel;
		voxel.setType(Voxel::Raw);
		voxel.setDensity(Voxel::MaxDensity);
		return voxel;
	}

	// helper: a Liquid voxel (carries density but never blocks movement)
	Voxel fullLiquid()
	{
		Voxel voxel;
		voxel.setType(Voxel::Liquid);
		voxel.setLiquidType(Voxel::Water);
		voxel.setDensity(Voxel::MaxDensity);
		return voxel;
	}

	// helper: empty Air voxel (the Voxel default ctor value is 0 = Air)
	Voxel airVoxel()
	{
		return Voxel();
	}

	// helper: an Object voxel (flora identity marker: carries a sheet id, no
	// density — Object <= LastNoDensity so getDensity() returns 0)
	Voxel objectVoxel(uint32 sheetId)
	{
		Voxel voxel;
		voxel.setType(Voxel::Object);
		voxel.setSheetId(sheetId);
		return voxel;
	}

	// fixture: a map volume with a fully materialized chunk: a ground slab
	// and selectable vertical features
	struct CTestMap
	{
		CDummyPager pager;
		CMapBase map;

		CTestMap()
			: pager()
			, map()
		{
			map.initMap(&pager, 64ull * 1024 * 1024);

			// prefill the whole chunk with Air so no cell read ever sees
			// uninitialized pager memory, then lay the ground slab
			for (sint32 x = 0; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = 0; z < ChunkSide; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), airVoxel());

			for (sint32 x = 0; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = 0; z <= GroundTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());
		}

		static NLMISC::CVector world(float x, float y, float z)
		{
			return NLMISC::CVector(x, y, z);
		}
	};

	// vertical full wall of Raw at voxel x = WallX
	struct CWallMap : public CTestMap
	{
		const sint32 WallX;

		CWallMap()
			: WallX(32)
		{
			for (sint32 y = 0; y < ChunkSide; ++y)
				for (sint32 z = 0; z < ChunkSide; ++z)
					map.setVoxelAt(TVoxelPos(WallX, y, z), fullSolid());
		}
	};

	// a wall of Liquid at voxel x = WallX with a Raw wall further east at
	// voxel x = WallX + 8
	struct CLiquidCurtainMap : public CTestMap
	{
		const sint32 WallX;

		CLiquidCurtainMap()
			: WallX(32)
		{
			for (sint32 y = 0; y < ChunkSide; ++y)
				for (sint32 z = 0; z < ChunkSide; ++z)
				{
					map.setVoxelAt(TVoxelPos(WallX, y, z), fullLiquid());
					map.setVoxelAt(TVoxelPos(WallX + 8, y, z), fullSolid());
				}
		}
	};

	// a step: for column x >= StepX the mass is filled up to voxel z = StepTop
	struct CStepMap : public CTestMap
	{
		const sint32 StepX;
		const sint32 StepTop;

		CStepMap()
			: StepX(24)
			, StepTop(20)
		{
			for (sint32 x = StepX; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = 0; z <= StepTop; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());
		}
	};

	// a plant stem: Object voxels sitting on the slab at column x = StemX
	// (issue #27 / plan D1: the stem's collision comes from its PACS
	// primitive, not from the voxel cells)
	struct CObjectStemMap : public CTestMap
	{
		const sint32 StemX;

		CObjectStemMap()
			: StemX(32)
		{
			for (sint32 y = 0; y < ChunkSide; ++y)
				for (sint32 z = GroundTopZ + 1; z <= 10; ++z)
					map.setVoxelAt(TVoxelPos(StemX, y, z), objectVoxel(42));
		}
	};

	// an Object curtain at voxel x = WallX with a Raw wall further east at
	// voxel x = WallX + 8
	struct CObjectCurtainMap : public CTestMap
	{
		const sint32 WallX;

		CObjectCurtainMap()
			: WallX(32)
		{
			for (sint32 y = 0; y < ChunkSide; ++y)
				for (sint32 z = 0; z < ChunkSide; ++z)
				{
					map.setVoxelAt(TVoxelPos(WallX, y, z), objectVoxel(42));
					map.setVoxelAt(TVoxelPos(WallX + 8, y, z), fullSolid());
				}
		}
	};

	// the live cliff cell decoded from the client cache (sector
	// 9223363236301111958, finding §6.12): the 4 columns of cell (1,53) carry
	// the exact density profiles that produce the crossings
	// 56.482 / 53.500 / 54.203 / 51.272, a ~75 degree ramp. The body stands at
	// sector-local voxel (1.926, 53.956); the column under it reads 56.482
	// (28.24 m) while the blended surface there is 51.587 (25.79 m), the 2.4 m
	// float the live session reported.
	struct CLiveCliffCellMap : public CTestMap
	{
		CLiveCliffCellMap()
		{
			auto put = [&](sint32 x, sint32 y, sint32 z, uint8 density)
			{
				Voxel voxel = fullSolid();
				voxel.setDensity(density);
				map.setVoxelAt(TVoxelPos(x, y, z), voxel);
			};

			// (1,53): solid through 55, partial 246 at 56, air at 57
			// -> 56 + (127.5 - 246) / (0 - 246) = 56.482
			for (sint32 z = 51; z <= 55; ++z)
				put(1, 53, z, Voxel::MaxDensity);
			put(1, 53, 56, 246);

			// (2,53): solid through 53, air at 54 -> 53.5
			for (sint32 z = 51; z <= 53; ++z)
				put(2, 53, z, Voxel::MaxDensity);

			// (1,54): solid through 53, partial 160 at 54, air at 55
			// -> 54 + (127.5 - 160) / (0 - 160) = 54.203
			for (sint32 z = 51; z <= 53; ++z)
				put(1, 54, z, Voxel::MaxDensity);
			put(1, 54, 54, 160);

			// (2,54): partial 140 at 51 over the slab, sub-threshold 94 at 52
			// -> 51 + (127.5 - 140) / (94 - 140) = 51.272
			put(2, 54, 51, 140);
			put(2, 54, 52, 94);
		}
	};

} // anonymous namespace

TEST(DynworldMapCollisionTest, IsBlockingVoxelFollowsTheTypeRule)
{
	// Air, Liquid and Object never block; Raw density drives the blocking field
	EXPECT_FALSE(CMapBase::isBlockingVoxel(airVoxel()));
	EXPECT_FALSE(CMapBase::isBlockingVoxel(fullLiquid()));
	EXPECT_TRUE(CMapBase::isBlockingVoxel(fullSolid()));

	Voxel objectVoxel;
	objectVoxel.setType(Voxel::Object);
	objectVoxel.setSheetId(42);
	EXPECT_FALSE(CMapBase::isBlockingVoxel(objectVoxel));
	EXPECT_FLOAT_EQ(CMapBase::getBlockingFieldDensity(objectVoxel), 0.f);
}

TEST(DynworldMapCollisionTest, IsBlockingPositionRespectsTheRuleInVolume)
{
	CWallMap testMap;

	// in front of the wall: air does not block
	EXPECT_FALSE(testMap.map.isBlockingPosition(TLoadingSector::InvalidId, CTestMap::world(2.f, 2.f, 2.f)));
	// inside the wall voxel: blocked
	EXPECT_TRUE(testMap.map.isBlockingPosition(TLoadingSector::InvalidId, CTestMap::world(float(testMap.WallX) / InvVoxelWorld, 2.f, 2.f)));
}

TEST(DynworldMapCollisionTest, TraceSegmentSweepsThroughAirOnly)
{
	CTestMap testMap;

	CMapBase::TSegmentHit hit;
	const bool blocked = testMap.map.traceSegment(
		TLoadingSector::InvalidId,
		CTestMap::world(1.f, 1.f, 2.51f), // air over the slab
		CTestMap::world(15.f, 1.f, 2.51f),
		hit);

	EXPECT_FALSE(blocked);
	EXPECT_FALSE(hit.m_hit);
	EXPECT_FLOAT_EQ(1.f, hit.m_t); // convention: t = 1 means the whole segment was free
	EXPECT_TRUE(hit.m_faceNormal.isNull());
}

TEST(DynworldMapCollisionTest, TraceSegmentHitsTheFirstBlockingWallFace)
{
	CWallMap testMap;

	// straight march east into the wall face: start voxel x = 4, end voxel
	// x = 36, wall cell x = 32: the face normal opposes the traversal move
	CMapBase::TSegmentHit hit;
	const bool blocked = testMap.map.traceSegment(
		TLoadingSector::InvalidId,
		CTestMap::world(2.f, 2.f, 2.f),
		CTestMap::world(18.f, 2.f, 2.f),
		hit);

	EXPECT_TRUE(blocked);
	EXPECT_TRUE(hit.m_hit);

	// first blocking cell is the west face of the wall column
	EXPECT_EQ(testMap.WallX, hit.m_voxelPos.x);
	EXPECT_EQ(4, hit.m_voxelPos.y); // world y = 2 m = voxel 4
	EXPECT_EQ(4, hit.m_voxelPos.z); // world z = 2 m = voxel 4 (air above the slab)

	// t at the rendered face: the sample-at-integer convention places the
	// full-density face half a voxel before the floor cell boundary, i.e. at
	// voxel x = WallX - 0.5 (docs/VoxelTerrainCollision.md §8.4)
	EXPECT_NEAR(((float(testMap.WallX) - 0.5f) / InvVoxelWorld - 2.f) / 16.f, hit.m_t, 1e-5f);

	EXPECT_FLOAT_EQ(-1.f, hit.m_faceNormal.x);
	EXPECT_FLOAT_EQ(0.f, hit.m_faceNormal.y);
	EXPECT_FLOAT_EQ(0.f, hit.m_faceNormal.z);
}

TEST(DynworldMapCollisionTest, TraceSegmentStartsEmbeddedHitsAtOnce)
{
	CWallMap testMap;

	// the start position sits on the wall sample itself (sample-at-integer
	// convention: voxel WallX spans [WallX-0.5, WallX+0.5] in world voxels)
	CMapBase::TSegmentHit hit;
	const bool blocked = testMap.map.traceSegment(
		TLoadingSector::InvalidId,
		CTestMap::world(float(testMap.WallX) / InvVoxelWorld, 2.f, 2.f),
		CTestMap::world(18.f, 2.f, 2.f),
		hit);

	EXPECT_TRUE(blocked);
	EXPECT_FLOAT_EQ(0.f, hit.m_t);
	EXPECT_EQ(testMap.WallX, hit.m_voxelPos.x);
	EXPECT_TRUE(hit.m_faceNormal.isNull()); // no face: callers treat this specially
}

TEST(DynworldMapCollisionTest, LiquidNeverBlocksButSolidsBehindStillDo)
{
	CLiquidCurtainMap testMap;

	{ // straight through the liquid curtain: nothing blocks (the segment ends
	  // between the liquid wall and the far solid wall)
		CMapBase::TSegmentHit hit;
		EXPECT_FALSE(testMap.map.traceSegment(
			TLoadingSector::InvalidId,
			CTestMap::world(2.f, 2.f, 2.f),
			CTestMap::world(18.f, 2.f, 2.f),
			hit));
		EXPECT_FALSE(hit.m_hit);
	}

	{ // deeper movement reaches the Raw wall behind the liquid
		CMapBase::TSegmentHit hit;
		const bool blocked = testMap.map.traceSegment(
			TLoadingSector::InvalidId,
			CTestMap::world(2.f, 2.f, 2.f),
			CTestMap::world(25.f, 2.f, 2.f),
			hit);

		EXPECT_TRUE(blocked);
		EXPECT_EQ(testMap.WallX + 8, hit.m_voxelPos.x);

		// t at the rendered face of the far wall (half a voxel before the
		// floor cell boundary)
		EXPECT_NEAR(((float(testMap.WallX + 8) - 0.5f) / InvVoxelWorld - 2.f) / 23.f, hit.m_t, 1e-5f);
	}
}

TEST(DynworldMapCollisionTest, ObjectStemDoesNotBlockMovementOrGround)
{
	// plan D1 (issue #27): Object voxels are flora identity markers, not
	// collision — the plant's blocking comes from its PACS primitive
	CObjectStemMap testMap;

	// inside the stem voxels: not a blocking position
	EXPECT_FALSE(testMap.map.isBlockingPosition(
		TLoadingSector::InvalidId,
		CTestMap::world(float(testMap.StemX) / InvVoxelWorld, 2.f, 2.f)));

	// a segment swept through the stem passes (Object carries no density in
	// the blocking field, so no iso crossing is ever detected)
	CMapBase::TSegmentHit hit;
	EXPECT_FALSE(testMap.map.traceSegment(
		TLoadingSector::InvalidId,
		CTestMap::world(2.f, 2.f, 2.f),
		CTestMap::world(18.f, 2.f, 2.f),
		hit));
	EXPECT_FALSE(hit.m_hit);

	// the ground field is density-based and Object carries no density: the
	// ground under the stem is still the slab top (2.5 voxels = 1.25 m)
	float height = -1.f;
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId,
		CTestMap::world(float(testMap.StemX) / InvVoxelWorld, 2.f, 20.f),
		height));
	EXPECT_NEAR(2.5f * VoxelWorld, height, 0.001f);

	// the blocking mass on top of the slab is unchanged by the stem voxels
	float topVoxelZ = -1.f;
	ASSERT_TRUE(testMap.map.getBlockingTopHeight(testMap.StemX, 4, 10, topVoxelZ));
	EXPECT_NEAR(2.5f, topVoxelZ, 0.001f);
}

TEST(DynworldMapCollisionTest, ObjectCurtainDoesNotHideTheSolidWallBehind)
{
	CObjectCurtainMap testMap;

	{ // straight through the Object curtain: nothing blocks
		CMapBase::TSegmentHit hit;
		EXPECT_FALSE(testMap.map.traceSegment(
			TLoadingSector::InvalidId,
			CTestMap::world(2.f, 2.f, 2.f),
			CTestMap::world(18.f, 2.f, 2.f),
			hit));
		EXPECT_FALSE(hit.m_hit);
	}

	{ // deeper movement reaches the Raw wall behind the Object curtain
		CMapBase::TSegmentHit hit;
		ASSERT_TRUE(testMap.map.traceSegment(
			TLoadingSector::InvalidId,
			CTestMap::world(2.f, 2.f, 2.f),
			CTestMap::world(25.f, 2.f, 2.f),
			hit));

		EXPECT_EQ(testMap.WallX + 8, hit.m_voxelPos.x);
		EXPECT_FLOAT_EQ(-1.f, hit.m_faceNormal.x);
		EXPECT_FLOAT_EQ(0.f, hit.m_faceNormal.y);
		EXPECT_FLOAT_EQ(0.f, hit.m_faceNormal.z);
	}

	// standing inside the Object curtain is not a blocking position
	EXPECT_FALSE(testMap.map.isBlockingPosition(
		TLoadingSector::InvalidId,
		CTestMap::world(float(testMap.WallX) / InvVoxelWorld, 2.f, 2.f)));
}

TEST(DynworldMapCollisionTest, TraceSegmentHandlesTheVerticalAxis)
{
	CStepMap testMap;

	// descend from high air west of the step into the ground slab
	CMapBase::TSegmentHit hit;
	const bool blocked = testMap.map.traceSegment(
		TLoadingSector::InvalidId,
		CTestMap::world(5.5f, 2.f, 15.f), // start voxel (11, 4, 30): air
		CTestMap::world(5.5f, 2.f, 1.0f), // end voxel (11, 4, 2): into the slab
		hit);

	EXPECT_TRUE(blocked);
	// first blocking cell is the slab top voxel itself (descended into it)
	EXPECT_EQ(GroundTopZ, hit.m_voxelPos.z);
	EXPECT_EQ(11, hit.m_voxelPos.x);
	EXPECT_EQ(4, hit.m_voxelPos.y);

	// the rendered slab top (full solid sample 2 under air sample 3) is at
	// voxel z = 2.5, which the segment crosses; the face normal still opposes
	// the downward move
	EXPECT_FLOAT_EQ(0.f, hit.m_faceNormal.x);
	EXPECT_FLOAT_EQ(0.f, hit.m_faceNormal.y);
	EXPECT_FLOAT_EQ(1.f, hit.m_faceNormal.z); // opposes the downward move
}

TEST(DynworldMapCollisionTest, GroundNormalIsUpOnFlatGround)
{
	CTestMap testMap;

	// standing above the slab: descend to the ground top voxel, which on a
	// flat surface must yield the exact upward normal
	NLMISC::CVector normal;
	Voxel groundVoxel;
	EXPECT_TRUE(testMap.map.getGroundNormal(
		TLoadingSector::InvalidId,
		CTestMap::world(2.f, 2.f, 2.f),
		normal, &groundVoxel));

	EXPECT_EQ(Voxel::Raw, groundVoxel.getType());
	EXPECT_EQ(Voxel::MaxDensity, groundVoxel.getDensity());
	EXPECT_FLOAT_EQ(0.f, normal.x);
	EXPECT_FLOAT_EQ(0.f, normal.y);
	EXPECT_FLOAT_EQ(1.f, normal.z);
}

TEST(DynworldMapCollisionTest, GroundNormalPointsAwayFromAStairStep)
{
	CStepMap testMap;

	// standing on top of the step, directly above the step edge column
	// (voxel x = StepX): the ground voxel has flat ground below (dense) and
	// air above, but the drop-off lies one cell west (air one cell west at
	// the same z where mass continues east): the outward normal therefore
	// points up and west, away from the drop-off, at exactly 45 degrees
	NLMISC::CVector normal;
	EXPECT_TRUE(testMap.map.getGroundNormal(
		TLoadingSector::InvalidId,
		CTestMap::world(float(testMap.StepX) / InvVoxelWorld, 2.f, float(testMap.StepTop + 1) / InvVoxelWorld + VoxelWorld / 4),
		normal));

	EXPECT_NEAR(-1.f / sqrt(2.f), normal.x, 1e-4f);
	EXPECT_NEAR(0.f, normal.y, 1e-4f);
	EXPECT_NEAR(1.f / sqrt(2.f), normal.z, 1e-4f);
}

TEST(DynworldMapCollisionTest, GroundNormalSearchIsBounded)
{
	CTestMap testMap;

	// deep empty column: with a small explicit search bound the query must
	// report a miss instead of walking forever (or into paged garbage)
	NLMISC::CVector normal;
	EXPECT_FALSE(testMap.map.getGroundNormal(
		TLoadingSector::InvalidId,
		CTestMap::world(2.f, 2.f, 20.f),
		normal, nullptr, 10));
}

TEST(DynworldMapCollisionTest, GroundNormalOnDeepWaterStopsAtTheLiquidTop)
{
	CTestMap testMap;

	// fill a water column above the slab at voxel x = 12, z 3..10: descending
	// from above stops at the first non-Air voxel, which is the liquid top
	for (sint32 y = 0; y < ChunkSide; ++y)
		for (sint32 z = 3; z <= 10; ++z)
			testMap.map.setVoxelAt(TVoxelPos(12, y, z), fullLiquid());

	NLMISC::CVector normal;
	Voxel groundVoxel;
	EXPECT_TRUE(testMap.map.getGroundNormal(
		TLoadingSector::InvalidId,
		CTestMap::world(6.f, 2.f, 15.f), // voxel (12, 4, 30): air above the water
		normal, &groundVoxel));

	// the liquid top voxel is reported, like getMeanHeight walks onto it;
	// its flat surface still yields the upward normal
	EXPECT_EQ(Voxel::Liquid, groundVoxel.getType());
	EXPECT_EQ(Voxel::MaxDensity, groundVoxel.getDensity());
	EXPECT_FLOAT_EQ(0.f, normal.x);
	EXPECT_FLOAT_EQ(0.f, normal.y);
	EXPECT_FLOAT_EQ(1.f, normal.z);
}

TEST(DynworldMapCollisionTest, GroundHeightIsTheIsoCrossingNotTheCellTop)
{
	CTestMap testMap;

	// a half-density surface cell (127, just below the 127.5 threshold) sits
	// on the full slab: the ground is the threshold crossing between the
	// solid sample 1 and that partial sample 2, i.e. 1 + 0.9961 voxel =
	// 1.9961 voxels = 0.998 m (sample-at-integer render convention, see
	// docs/VoxelTerrainCollision.md §8.4), not the floored cell top
	Voxel partial = fullSolid();
	partial.setDensity(Voxel::MaxDensity / 2);
	for (sint32 x = 0; x < ChunkSide; ++x)
		for (sint32 y = 0; y < ChunkSide; ++y)
			testMap.map.setVoxelAt(TVoxelPos(x, y, GroundTopZ), partial);

	float height = -1.f;
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId, CTestMap::world(2.f, 2.f, 2.f), height));
	EXPECT_NEAR(0.998f, height, 0.001f);

	// the crossing is continuous across the threshold: a sample just ABOVE
	// the threshold becomes the solid sample and the crossing moves to the
	// next edge, landing at the same place (2.0039 voxels = 1.002 m)
	Voxel justSolid = fullSolid();
	justSolid.setDensity(Voxel::MaxDensity / 2 + 1);
	for (sint32 x = 0; x < ChunkSide; ++x)
		for (sint32 y = 0; y < ChunkSide; ++y)
			testMap.map.setVoxelAt(TVoxelPos(x, y, GroundTopZ), justSolid);

	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId, CTestMap::world(2.f, 2.f, 2.f), height));
	EXPECT_NEAR(1.002f, height, 0.001f);
}

TEST(DynworldMapCollisionTest, GroundHeightReportsNoGroundOnAnEmptyColumn)
{
	CTestMap testMap;

	// deep air column: the bounded descent must report a miss instead of
	// walking to the chunk floor (or past it)
	float height = -1.f;
	EXPECT_FALSE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId, CTestMap::world(2.f, 2.f, 20.f), height, 10));
}

TEST(DynworldMapCollisionTest, GroundHeightBlendsLaterallyBetweenColumns)
{
	CTestMap testMap;

	// gentle lateral ramp: every column's top solid sample is partial
	// (density 255 down to 131), so the iso crossing descends with x by a
	// fraction of a voxel per column — the rendered surface is a smooth
	// slope, not a per-column staircase
	for (sint32 x = 0; x < ChunkSide; ++x)
	{
		Voxel top = fullSolid();
		top.setDensity(Voxel::MaxDensity - 4 * x);
		for (sint32 y = 0; y < ChunkSide; ++y)
			testMap.map.setVoxelAt(TVoxelPos(x, y, GroundTopZ), top);
	}

	// column crossings (sample-at-integer render convention):
	// x = 16 (density 191): 2 + (127.5 - 191) / (0 - 191) = 2.3325 voxels
	// x = 17 (density 187): 2 + (127.5 - 187) / (0 - 187) = 2.3182 voxels
	float h16 = -1.f, h17 = -1.f, hMid = -1.f;
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId, CTestMap::world(16.f / InvVoxelWorld, 2.f, 2.f), h16));
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId, CTestMap::world(17.f / InvVoxelWorld, 2.f, 2.f), h17));
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId, CTestMap::world(16.5f / InvVoxelWorld, 2.f, 2.f), hMid));

	EXPECT_NEAR(2.3325f * VoxelWorld, h16, 0.001f);
	EXPECT_NEAR(2.3182f * VoxelWorld, h17, 0.001f);
	// halfway between two sample columns the ground is the average of their
	// crossings (bilinear blend): the height varies continuously with x
	// instead of snapping to the column under the body
	EXPECT_NEAR(0.5f * (h16 + h17), hMid, 1e-5f);
}

TEST(DynworldMapCollisionTest, GroundHeightBlendsAcrossASteepCellAndReportsItUnwalkable)
{
	CStepMap testMap;

	// one voxel west of the step edge the 4 surrounding columns straddle a
	// full-height cliff (18 voxels). The height must follow the blended mesh
	// across the cell: the old exact-column fallback returned the column's own
	// top, which floated the body up to 2.4 m above the rendered surface at a
	// live cliff edge (finding §6.12). The steep cell is reported unwalkable
	// so the move rule refuses to enter it instead of climbing the face.
	float low = -1.f, edge = -1.f, inside = -1.f;
	bool lowWalkable = false, edgeWalkable = true, insideWalkable = true;
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId,
		CTestMap::world(float(testMap.StepX - 2) / InvVoxelWorld, 2.f, 2.f), low,
		4 * TLoadingSector::SideSizeInVoxels, &lowWalkable));
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId,
		CTestMap::world(float(testMap.StepX - 1) / InvVoxelWorld, 2.f, 2.f), edge,
		4 * TLoadingSector::SideSizeInVoxels, &edgeWalkable));
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId,
		CTestMap::world((float(testMap.StepX) - 0.25f) / InvVoxelWorld, 2.f, 2.f), inside,
		4 * TLoadingSector::SideSizeInVoxels, &insideWalkable));

	// flat slab west of the face: solid sample 2 under air sample 3 -> 1.25 m
	EXPECT_NEAR(2.5f * VoxelWorld, low, 0.001f);
	EXPECT_TRUE(lowWalkable);

	// the face cell starts at the slab level and ramps to the plateau across
	// its width: 2.5 + 18 * 0.75 = 16.0 voxels = 8.0 m three quarters in;
	// the whole cell is a 87 degree face, too steep to walk
	EXPECT_NEAR(2.5f * VoxelWorld, edge, 0.001f);
	EXPECT_FALSE(edgeWalkable);
	EXPECT_NEAR(16.0f * VoxelWorld, inside, 0.001f);
	EXPECT_FALSE(insideWalkable);
}

TEST(DynworldMapCollisionTest, GroundHeightAtALiveCliffCellFollowsTheMeshNotTheColumn)
{
	// the live cell decoded from the client cache (sector
	// 9223363236301111958, finding §6.12): the body stands at sector-local
	// voxel (1.926, 53.956), inside the cell (1,53), whose 4 column crossings
	// are 56.482 / 53.500 / 54.203 / 51.272 — a ~75 degree ramp
	CLiveCliffCellMap testMap;

	const float bodyZ = 28.241f; // the old exact-column ground, in meters
	const NLMISC::CVector bodyPos =
		CTestMap::world(1.926f * VoxelWorld, 53.956f * VoxelWorld, bodyZ);

	// the exact column under the body still reads 56.482 voxels = 28.241 m:
	// that is what the old exact-column fallback returned, so the body floated
	// 2.4 m above the rendered surface. Queried from well above so the value
	// comes from the descent + crossing, not from the input z.
	float columnHeight = -1.f;
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId,
		CTestMap::world(1.f * VoxelWorld, 53.f * VoxelWorld, 40.f), columnHeight));
	EXPECT_NEAR(28.241f, columnHeight, 0.001f);

	// at the body's fractional position the blended surface is 51.587 voxels =
	// 25.79 m (the trilinear field crossing there is 51.63 voxels, i.e. 25.82 m:
	// the blend matches the rendered mesh, not the column)
	float height = -1.f;
	bool walkable = true;
	ASSERT_TRUE(testMap.map.getGroundHeight(
		TLoadingSector::InvalidId, bodyPos, height,
		4 * TLoadingSector::SideSizeInVoxels, &walkable));
	EXPECT_NEAR(25.79f, height, 0.01f);

	// a ~75 degree ramp: not walkable, so a body on walkable ground is refused
	// entry; a body already there (the live session) is recognised as invalid
	// and may move out in any direction
	EXPECT_FALSE(walkable);
}

TEST(DynworldMapCollisionTest, SubThresholdWallDoesNotBlockButSolidDoes)
{
	CTestMap testMap;

	// a wall of 15% Raw (38) is invisible in the marching-cubes mesh (below
	// threshold) and must not block the sweep
	Voxel invisible = fullSolid();
	invisible.setDensity(Voxel::MaxDensity * 15 / 100);
	for (sint32 y = 0; y < ChunkSide; ++y)
		for (sint32 z = 3; z < ChunkSide; ++z)
			testMap.map.setVoxelAt(TVoxelPos(32, y, z), invisible);

	CMapBase::TSegmentHit hit;
	EXPECT_FALSE(testMap.map.traceSegment(
		TLoadingSector::InvalidId,
		CTestMap::world(2.f, 2.f, 2.f),
		CTestMap::world(18.f, 2.f, 2.f),
		hit));

	// raise the same wall above the threshold: it blocks, and because the
	// entering cell is only partially dense the face is refined INSIDE the
	// cell (tInterp > 0.5 pushes the crossing past the cell boundary)
	Voxel partialWall = fullSolid();
	partialWall.setDensity(200);
	for (sint32 y = 0; y < ChunkSide; ++y)
		for (sint32 z = 3; z < ChunkSide; ++z)
			testMap.map.setVoxelAt(TVoxelPos(32, y, z), partialWall);

	ASSERT_TRUE(testMap.map.traceSegment(
		TLoadingSector::InvalidId,
		CTestMap::world(2.f, 2.f, 2.f),
		CTestMap::world(18.f, 2.f, 2.f),
		hit));

	EXPECT_EQ(32, hit.m_voxelPos.x);
	// nearest-sample grid: q-boundary crossing t = (32 - 4.5) / 32 = 0.859375;
	// the iso crossing between the air sample (0) and the 200 sample is
	// (127.5 - 0) / (200 - 0) = 0.6375 of the way, i.e. 0.1375 voxel past the
	// boundary over a 32-voxel move
	EXPECT_NEAR(0.859375f + 0.1375f / 32.f, hit.m_t, 1e-5f);
}

TEST(DynworldMapCollisionTest, BlockingTopHeightUsesTheIsoCrossing)
{
	CTestMap testMap;

	// solid cell 2 topped by a sub-threshold cell 3 (100): the top of the
	// blocking mass is the iso crossing between them, not the cell top
	Voxel partial = fullSolid();
	partial.setDensity(100);
	for (sint32 x = 0; x < ChunkSide; ++x)
		for (sint32 y = 0; y < ChunkSide; ++y)
			testMap.map.setVoxelAt(TVoxelPos(x, y, GroundTopZ + 1), partial);

	float topVoxelZ = -1.f;
	ASSERT_TRUE(testMap.map.getBlockingTopHeight(4, 4, GroundTopZ, topVoxelZ));
	// 2 + (127.5 - 255) / (100 - 255) = 2 + 0.8226 = 2.8226 voxels
	// (sample-at-integer render convention)
	EXPECT_NEAR(2.8226f, topVoxelZ, 0.001f);
}
