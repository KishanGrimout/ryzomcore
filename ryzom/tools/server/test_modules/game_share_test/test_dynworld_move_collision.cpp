#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include <nel/pacs/primitive_block.h>

#include <game_share/dynworld/dyn_global_retriever.h>
#include <game_share/dynworld/dyn_move_container.h>
#include <game_share/dynworld/dyn_water_defs.h>
#include <game_share/dynworld/map.h>

// Test suite for CDynGlobalRetriever::testCylinderMove, the real movement
// collision test added for GitHub issue #2 (phase B2 of
// docs/PLAYER_WALL_CLIFF_COLLISION_PLAN.md). It consumes the B1 CMapBase
// helpers (traceSegment / getGroundNormal / isBlockingVoxel) and returns
// PACS collision descs with CSurfaceIdent(-1,-1) so the move container's
// reaction path slides the primitive along the blocking face.
//
// Geometry conventions (voxel = 0.5 m; the 64^3 chunk spans 0..31.5 m):
// - ground slab: voxel z 0..2 filled with full-density Raw; the resulting
//   getMeanHeight stand z on flat ground is 1.25 m (sample-at-integer render
//   convention: full solid sample 2 under air sample 3 crosses at 2.5 voxels)
// - the test entity stands on the ground (estimation z = stand z); its
//   feet cell is the surface sample z 2, and the body sweep samples are the
//   three cells above it (z 3..5)
// moves in the tests are short, realistic per-tick displacements
// coordinates stay positive so voxel-space floor() is exact

namespace {

	// PolyVox chunk construction asserts a non-null pager even though it is
	// only contacted on pageIn/pageOut; provide a no-op one
	class CDummyPager : public TVolume::Pager
	{
	public:
		void pageIn(const TRegion &region, TVolume::Chunk *pChunk) override {}
		void pageOut(const TRegion &region, TVolume::Chunk *pChunk) override {}
	};

	const sint32 ChunkSide = TLoadingSector::SideSizeInVoxels; // 64
	const float VoxelWorld = TLoadingSector::VoxelSize; // 0.5 m
	const float InvVoxelWorld = TLoadingSector::InvVoxelSize; // 2 voxels per meter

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

	// helper: dyn water (Liquid/Water, density 0: invisible to the iso field)
	Voxel dynWaterVoxel()
	{
		Voxel voxel;
		voxel.setType(Voxel::Liquid);
		voxel.setLiquidType(Voxel::Water);
		voxel.setDensity(0);
		return voxel;
	}

	// fixture: a map volume with a fully materialized chunk holding a ground
	// slab; everything else is Air
	struct CTestMap
	{
		CDummyPager pager;
		CMapBase map;
		CDynGlobalRetriever retriever;

		CTestMap()
			: pager()
			, map()
			, retriever(nullptr, &map)
		{
			map.initMap(&pager, 64ull * 1024 * 1024);

			for (sint32 x = 0; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = 0; z < ChunkSide; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), Voxel());

			for (sint32 x = 0; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = 0; z <= GroundTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());
		}

		static const sint32 GroundTopZ = 2;
		static const float GroundStandZ;

		// a global position at (x,y) standing on the flat ground
		static NLPACS::UGlobalPosition posAt(float x, float y)
		{
			NLPACS::UGlobalPosition pos;
			pos.InstanceId = TLoadingSector::InvalidId;
			pos.LocalPosition.Surface = -1;
			pos.LocalPosition.Estimation = NLMISC::CVector(x, y, GroundStandZ);
			return pos;
		}
	};

	const float CTestMap::GroundStandZ = 1.25f;

	// vertical full wall of Raw at voxel x = WallX: a real wall face of any
	// height, well above the body sweep cells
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

	// a Liquid wall at voxel x = LiquidWallX with a Raw wall further east at
	// voxel x = LiquidWallX + 8
	struct CLiquidCurtainMap : public CTestMap
	{
		const sint32 LiquidWallX;

		CLiquidCurtainMap()
			: LiquidWallX(32)
		{
			for (sint32 y = 0; y < ChunkSide; ++y)
				for (sint32 z = 0; z < ChunkSide; ++z)
				{
					map.setVoxelAt(TVoxelPos(LiquidWallX, y, z), fullLiquid());
					map.setVoxelAt(TVoxelPos(LiquidWallX + 8, y, z), fullSolid());
				}
		}
	};

	// Swim fixture: the water plane is voxel z 0 (world 0.25 m), the basin is
	// deep over a lakebed at voxel -16, a submerged ridge tops out below the
	// plane, the shore reaches the plane and a full-height wall stands on it.
	// Exercises the water branch of getMeanHeight/testCylinderMove: a swimmer
	// must ignore the submerged terrain and stop only at terrain above the
	// plane.
	struct CSwimMap : public CTestMap
	{
		static const sint32 RidgeX = 8;
		static const sint32 ShoreX = 20;
		static const sint32 WallX = 24;

		CSwimMap()
		{
			// drop the flat ground slab from the base fixture
			for (sint32 x = 0; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = 0; z <= GroundTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), Voxel());

			// lakebed at voxel -16, water up to the plane (voxel 0)
			for (sint32 x = 0; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
				{
					map.setVoxelAt(TVoxelPos(x, y, -16), fullSolid());
					for (sint32 z = -15; z <= 0; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), dynWaterVoxel());
				}

			// submerged ridge: top sample z=-2 (iso surface ~1.25 m under
			// the plane), still a water column at voxel 0
			for (sint32 x = RidgeX; x <= RidgeX + 1; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = -16; z <= -2; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());

			// shore at the plane: solid up to sample z=0 (surface at 0.25 m)
			for (sint32 x = ShoreX; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = -16; z <= 0; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());

			// full-height wall on the land
			for (sint32 y = 0; y < ChunkSide; ++y)
				for (sint32 z = -16; z <= 30; ++z)
					map.setVoxelAt(TVoxelPos(WallX, y, z), fullSolid());
		}

		// a swimmer floating on the water plane
		static NLPACS::UGlobalPosition swimPosAt(float x, float y)
		{
			NLPACS::UGlobalPosition pos = posAt(x, y);
			pos.LocalPosition.Estimation.z = DynWater::planeWorldZ();
			return pos;
		}

		// the same swimmer expressed in the sector (0,0,-1) frame: its origin
		// is world z -32 m, so the plane (world 0.25 m) is 32.25 m local. The
		// deep water lives in that z sector (the lakebed at voxel -16 is below
		// its lower face); a plane height injected raw into this frame made
		// every move out of the water measure the 32 m sector origin as a
		// cliff (see waterPlaneLocalZ in dyn_global_retriever.cpp).
		static NLPACS::UGlobalPosition swimPosAtSectorLocal(float x, float y)
		{
			NLPACS::UGlobalPosition pos = posAt(x, y);
			pos.InstanceId = TLoadingSector::s_posToId(0, 0, -1);
			pos.LocalPosition.Estimation.z = DynWater::planeWorldZ() + float(TLoadingSector::SideSize);
			return pos;
		}
	};

	// a bank standing one metre above the water plane, deep water east of
	// BankX: stepping off the bank into the water must not be a cliff refusal
	struct CBankMap : public CTestMap
	{
		static const sint32 BankX = 16;

		CBankMap()
		{
			for (sint32 x = BankX; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
				{
					for (sint32 z = 0; z <= GroundTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), Voxel());
					map.setVoxelAt(TVoxelPos(x, y, -16), fullSolid());
					for (sint32 z = -15; z <= 0; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), dynWaterVoxel());
				}
		}
	};

	// the same bank raised well above the water-entry drop: columns west of
	// BankX are filled up to voxel HighTopZ (top face at 3.75 m, i.e. 3.5 m
	// above the plane). A rim that high over a water-filled hole is a cliff,
	// not a bank entry.
	struct CHighBankMap : public CTestMap
	{
		static const sint32 BankX = 16;
		static const sint32 HighTopZ = 7;

		CHighBankMap()
		{
			for (sint32 x = 0; x < BankX; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = GroundTopZ + 1; z <= HighTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());

			for (sint32 x = BankX; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
				{
					for (sint32 z = 0; z <= GroundTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), Voxel());
					map.setVoxelAt(TVoxelPos(x, y, -16), fullSolid());
					for (sint32 z = -15; z <= 0; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), dynWaterVoxel());
				}
		}

		// standing on the high rim (stand z of a column topped at HighTopZ)
		static NLPACS::UGlobalPosition rimPosAt(float x, float y)
		{
			NLPACS::UGlobalPosition pos = posAt(x, y);
			pos.LocalPosition.Estimation.z = (float(HighTopZ) + 0.5f) * VoxelWorld;
			return pos;
		}
	};

	// a bump/step: for columns x >= StepX the mass is filled up to
	// voxel z = GroundTopZ + ExtraVoxels (ExtraVoxels = 1 -> 1-voxel step,
	// 2 -> a one-metre face)
	struct CBumpMap : public CTestMap
	{
		const sint32 StepX;
		const sint32 ExtraVoxels;
		const sint32 StepTopZ;

		CBumpMap(sint32 extraVoxels)
			: StepX(24)
			, ExtraVoxels(extraVoxels)
			, StepTopZ(GroundTopZ + extraVoxels)
		{
			for (sint32 x = StepX; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = 0; z <= StepTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());
		}
	};

	// a tall plateau east of voxel x = StepX, rising to voxel z = 20
	struct CStepMap : public CTestMap
	{
		const sint32 StepX;

		CStepMap()
			: StepX(24)
		{
			for (sint32 x = StepX; x < ChunkSide; ++x)
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = 0; z <= 20; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());
		}
	};

	// a gentle downslope: east of voxel x = DipX the ground drops ONE voxel
	// (the top slab voxel is removed); the surface voxel west of the rim and
	// the dip floor voxels sit at half density like generated terrain does.
	// With the start z snapped onto the start column surface voxel base (the
	// previous accepted position), the start column enters getMeanHeight
	// through the climb-out path and the dip column through the descent path;
	// before both paths were unified the climb path read one voxel high and a
	// one-voxel descent was reported as a two-voxel drop (phantom block)
	struct CGentleDipMap : public CTestMap
	{
		static const sint32 DipX = 20; // world x = 10 m

		CGentleDipMap()
		{
			for (sint32 y = 0; y < ChunkSide; ++y)
			{
				// the start column (voxel x = DipX - 4): a partial surface
				// voxel, so the snapped stand z (its base) lies inside it
				Voxel rim = fullSolid();
				rim.setDensity(Voxel::MaxDensity / 2);
				map.setVoxelAt(TVoxelPos(DipX - 4, y, GroundTopZ), rim);

				// the dip: air above, half-density surface voxel below
				Voxel dipFloor = fullSolid();
				dipFloor.setDensity(Voxel::MaxDensity / 2);
				for (sint32 x = DipX; x < ChunkSide; ++x)
				{
					map.setVoxelAt(TVoxelPos(x, y, GroundTopZ), Voxel());
					map.setVoxelAt(TVoxelPos(x, y, GroundTopZ - 1), dipFloor);
				}
			}
		}
	};

	// fixture: a straight ramp rising `voxelsPerColumn` per column east of
	// voxel x = SlopeX. One voxel per column is 45 degrees, inside the
	// MaxWalkableNormalZ limit; two is a 63-degree cliff face. The raw column
	// top therefore sits a whole voxel above the blended surface at the body,
	// the live stair-step shape that used to read as a wall (the body could
	// walk down the slope but not climb back up).
	struct CSlopeMap : public CTestMap
	{
		static const sint32 SlopeX = 20;

		CSlopeMap(sint32 voxelsPerColumn)
		{
			for (sint32 x = SlopeX; x < ChunkSide; ++x)
			{
				const sint32 top = GroundTopZ + (x - SlopeX) * voxelsPerColumn;
				for (sint32 y = 0; y < ChunkSide; ++y)
					for (sint32 z = GroundTopZ; z <= top && z < ChunkSide; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());
			}
		}
	};

	// fixture: a slab with a THIN marched-cubes surface band: the top slab
	// voxel sits at partial density (15%, a lattice sample just under
	// threshold) like generated terrain around its surface; pins how the
	// ground walk and the wall filter treat a partial surface voxel
	struct CPartialSheetMap : public CTestMap
	{
		static const sint32 SheetZ = 3; // the partial band voxel

		CPartialSheetMap()
		{
			for (sint32 y = 0; y < ChunkSide; ++y)
				for (sint32 x = 0; x < ChunkSide; ++x)
				{
					map.setVoxelAt(TVoxelPos(x, y, GroundTopZ + 1), fullSolid());
					Voxel sheet = fullSolid();
					sheet.setDensity(Voxel::MaxDensity * 15 / 100);
					map.setVoxelAt(TVoxelPos(x, y, GroundTopZ + 2), sheet);
				}
		}
	};

	// fixture: a cliff lip. The slab ends at voxel x = EdgeX; east of it is
	// void (no ground at all) and the lip column itself holds only a lone
	// sub-threshold Raw band over the void, like generated terrain at a cliff
	// edge. That column has no iso crossing, so the marching-cubes mesh has
	// no surface there and the mesh visually drops at the lip.
	struct CCliffLipMap : public CTestMap
	{
		static const sint32 EdgeX = 24; // world x = 12 m

		CCliffLipMap()
		{
			for (sint32 y = 0; y < ChunkSide; ++y)
			{
				for (sint32 x = EdgeX; x < ChunkSide; ++x)
					for (sint32 z = 0; z <= GroundTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), Voxel());

				Voxel band = fullSolid();
				band.setDensity(47); // sub-threshold: invisible in the mesh
				map.setVoxelAt(TVoxelPos(EdgeX, y, GroundTopZ + 1), band);
			}
		}
	};

	// convenient accessors to the desc content
	const NLPACS::CCollisionSurfaceDesc &firstDesc(NLPACS::CCollisionSurfaceTemp &cst)
	{
		return *cst.CollisionDescs.begin();
	}
} // anonymous namespace

TEST(DynworldMoveCollisionTest, FlatSweepProducesNoCollisionDesc)
{
	CTestMap testMap;

	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(10.f, 4.f),
		NLMISC::CVector(6.f, 0.f, 0.f),
		0.4f,
		cst);

	// the container contract: always the live desc vector, empty when free
	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, WallColumnBlocksAtTheFaceWithANormal)
{
	CWallMap testMap;

	// march east into the full-height wall face. Sample-at-integer render
	// convention puts the full-density face at world x = 15.75 m (voxel 31.5);
	// the radius-0.4 leading ray starts at x = 12.4, so the body touches at
	// t = (15.75 - 12.4) / 8 = 0.41875, face normal toward -x
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(12.f, 4.f),
		NLMISC::CVector(8.f, 0.f, 0.f),
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);

	EXPECT_NEAR(0.41875, desc.ContactTime, 1e-5);
	EXPECT_NEAR(-1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.z, 1e-9);

	// unresolvable surface: the move container treats this as a wall
	EXPECT_EQ(-1, desc.ContactSurface.RetrieverInstanceId);
	EXPECT_EQ(-1, desc.ContactSurface.SurfaceId);
}

TEST(DynworldMoveCollisionTest, BodyFlushAgainstAWallCanWalkAway)
{
	CWallMap testMap;

	// the body stopped flush against the rendered wall face at x = 15.75 m
	// (radius 0.4 -> axis at x = 15.35). Walking AWAY must stay free: the
	// radius-ray sample on the wall side starts embedded in the solid (t = 0)
	// and used to pin the body there forever. Only contacts whose normal
	// opposes the move may block, so this embedded hit (normal along the move)
	// is ignored and the body escapes.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(15.35f, 4.f),
		NLMISC::CVector(-1.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, BodyFlushAgainstAWallStillBlocksMovingIn)
{
	CWallMap testMap;

	// from the same flush position, walking INTO the wall is still refused:
	// the wall-side radius ray is embedded (t = 0) and its outward normal
	// opposes the move. Guards the walk-away fix against muting the block.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(15.35f, 4.f),
		NLMISC::CVector(1.f, 0.f, 0.f),
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);

	EXPECT_NEAR(0.0, desc.ContactTime, 1e-5);
	EXPECT_NEAR(-1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
}

TEST(DynworldMoveCollisionTest, WaterColumnsReportTheWaterPlaneAsMeanHeight)
{
	CSwimMap testMap;

	// A swimmer's PACS/ground z is the lakebed, so query with that z: the
	// column surface is still the shared water plane (stock PACS returns the
	// water height for an underwater surface).
	NLPACS::UGlobalPosition pos = CSwimMap::swimPosAt(2.f, 4.f);
	EXPECT_FLOAT_EQ(DynWater::planeWorldZ(), testMap.retriever.getMeanHeight(pos));

	pos.LocalPosition.Estimation.z = -5.f;
	EXPECT_FLOAT_EQ(DynWater::planeWorldZ(), testMap.retriever.getMeanHeight(pos));
}

TEST(DynworldMoveCollisionTest, SwimmingIgnoresSubmergedTerrain)
{
	CSwimMap testMap;

	// From deep water across the submerged ridge (top ~1.25 m under the
	// plane): free. The old lakebed anchor swept the body through the ridge
	// and refused the move.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CSwimMap::swimPosAt(2.f, 4.f),
		NLMISC::CVector(2.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, SwimmingStopsAtTerrainAboveTheWaterPlane)
{
	CSwimMap testMap;

	// Swim east over the shore (ground exactly at the plane) into the wall:
	// the wall face at world x = 11.75 is the only contact (the body sweep is
	// anchored on the water plane, not on the lakebed). The move is long
	// enough that the destination (world x = 16, a flat shore column away
	// from the wall) stays walkable: with the old 3.5 m move the destination
	// blend contained the wall column itself, the steep-destination rule
	// refused head-on and the wall sweep was never reached.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CSwimMap::swimPosAt(8.f, 4.f),
		NLMISC::CVector(8.f, 0.f, 0.f),
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);
	EXPECT_NEAR((11.75f - 8.4f) / 8.f, desc.ContactTime, 1e-5);
	EXPECT_NEAR(-1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
}

TEST(DynworldMoveCollisionTest, WalkingIntoWaterFromABankIsAllowed)
{
	CBankMap testMap;

	// The water destination supports the body, so the one-metre downward step
	// off the bank is not a cliff refusal (the old rule only looked at the
	// ground delta and blocked any bank deeper than the walkable step).
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(6.f, 4.f),
		NLMISC::CVector(2.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, WalkingIntoWaterFromATallRimIsRefused)
{
	CHighBankMap testMap;

	// A rim several metres above the plane is a cliff, not a bank entry: the
	// unbounded water allowance answered "water" for the flooded destination
	// column regardless of the body height, so approaching a water-filled
	// hole snapped the body off the rim into the hole (doMove z snap) and
	// trapped it there (no climbable ground in a water column). Beyond the
	// water-entry drop the move must measure as the cliff it is: blocked at
	// once, the body never leaves the rim.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CHighBankMap::rimPosAt(6.f, 4.f),
		NLMISC::CVector(2.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);

	EXPECT_NEAR(0.0, desc.ContactTime, 1e-5);
	EXPECT_NEAR(-1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
}

TEST(DynworldMoveCollisionTest, WaterPlaneHeightIsReturnedInTheSectorLocalFrame)
{
	CSwimMap testMap;

	// Deep water in the sector (0,0,-1) frame (origin world z = -32 m): the
	// plane world z 0.25 m is 32.25 m in that frame. getGroundHeight and the
	// whole PACS estimation frame are sector-local, so returning the raw
	// world plane here pinned the body 32 m under the surface and made every
	// exit move measure the sector origin as a cliff.
	NLPACS::UGlobalPosition pos = CSwimMap::swimPosAtSectorLocal(2.f, 4.f);
	EXPECT_FLOAT_EQ(DynWater::planeWorldZ() + float(TLoadingSector::SideSize),
		testMap.retriever.getMeanHeight(pos));
}

TEST(DynworldMoveCollisionTest, ExitingWaterOntoAShoreAcrossASectorFrameIsAllowed)
{
	CSwimMap testMap;

	// Swim east from deep water onto the shore (ground exactly at the plane)
	// with the body expressed in the sector (0,0,-1) frame: the ground delta
	// must measure bank - plane (0 here), not the 32 m sector origin. The
	// un-converted frame refused every move out of the water.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CSwimMap::swimPosAtSectorLocal(18.f, 4.f),
		NLMISC::CVector(3.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, SingleVoxelBumpIsAutoStepped)
{
	CBumpMap testMap(1);

	// run onto the 1-voxel step (0.5 m): accepted without any desc
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(8.f, 4.f),
		NLMISC::CVector(8.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());

	// and the destination ground is the step top (full solid sample 3 under
	// air sample 4 crosses at 3.5 voxels = 1.75 m)
	NLPACS::UGlobalPosition endPos;
	endPos.InstanceId = TLoadingSector::InvalidId;
	endPos.LocalPosition.Estimation = NLMISC::CVector(16.f, 4.f, CTestMap::GroundStandZ);
	EXPECT_FLOAT_EQ(1.75f, testMap.retriever.getMeanHeight(endPos));
}

TEST(DynworldMoveCollisionTest, WalkableSteepSlopeIsClimbedAndDescended)
{
	CSlopeMap testMap(1);

	// the body stands between voxel columns 30 and 31 on a 45-degree ramp
	// (one voxel rise per 0.5 m column, at the walkable limit). A normal
	// per-tick move uphill used to be refused: the uphill silhouette ray
	// starts one raw column top above the blended start ground (the start
	// ground is a 4-column blend), which the old start-anchored auto-step
	// test read as a wall. The slope is walkable, so the climb must be free.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *up = testMap.retriever.testCylinderMove(
		CTestMap::posAt(15.25f, 4.f),
		NLMISC::CVector(0.14f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, up);
	ASSERT_TRUE(up->empty());

	// descending the same ramp is free too (the uphill contact normal points
	// along the move and never blocks a downhill step)
	const NLPACS::TCollisionSurfaceDescVector *down = testMap.retriever.testCylinderMove(
		CTestMap::posAt(15.39f, 4.f),
		NLMISC::CVector(-0.14f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, down);
	ASSERT_TRUE(down->empty());
}

TEST(DynworldMoveCollisionTest, SteeperThanWalkableRampIsStillRefused)
{
	CSlopeMap testMap(2);

	// two voxels per column is a 63-degree face: not walkable ground. Walk
	// from the flat foot into the first steep cell (the destination cell is
	// steeper than MaxWalkableNormalZ), so the climb is refused even though
	// the excursion criterion above accepts one-voxel stair-steps on
	// walkable ground. Starting on the face itself would be the invalid-start
	// recovery case instead (free to leave).
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(9.8f, 4.f), // flat foot, voxel x 19.6
		NLMISC::CVector(0.6f, 0.f, 0.f), // destination voxel x 20.8: steep cell
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	EXPECT_NEAR(0.0, firstDesc(cst).ContactTime, 1e-5);
}

TEST(DynworldMoveCollisionTest, GentleOneVoxelDownslopeIsNotPhantomBlocked)
{
	CGentleDipMap testMap;

	// iso ground (plan B7): the surface is the threshold crossing between the
	// solid sample and the half-density sample above it, continuous. The start
	// column's rim (d127 on a full sample) reads 0.998, the dip floor (d127 on
	// the full slab) 0.498: exactly one voxel apart, so the descent is
	// walkable. (The old base+fraction+floor read 1.0 / 0.5.)
	NLPACS::UGlobalPosition startPos = CTestMap::posAt(8.f, 4.f);
	startPos.LocalPosition.Estimation.z = 1.0f;
	NLPACS::UGlobalPosition endPos(startPos);
	endPos.LocalPosition.Estimation.x += 2.f; // world x = 10 m: dip column
	EXPECT_NEAR(0.998f, testMap.retriever.getMeanHeight(startPos), 0.001f);
	EXPECT_NEAR(0.498f, testMap.retriever.getMeanHeight(endPos), 0.001f);

	// a one-voxel descent is walkable: no desc of any kind
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		startPos,
		NLMISC::CVector(2.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

	// fixture: the ground slab / flat surface positioned at a far world
	// offset (-100 m, +90 m): a real nonzero sector id, with a negative x
	// sector, exercising the exact id <-> position conversion the client
	// runtime uses for its primitives (all near-origin tests use InvalidId,
	// which short-circuits those conversions)
	struct CFarSectorMap : public CTestMap
	{
		static const sint32 VoxelOffsetX = -201; // world x = -100.5 m (covers the stand at -100.3)
		static const sint32 VoxelOffsetY = 180;  // world y = +90 m
		static const sint32 Extent = 64;         // 32 m, one full sector

		CFarSectorMap()
		{
			for (sint32 x = VoxelOffsetX; x < VoxelOffsetX + Extent; ++x)
				for (sint32 y = VoxelOffsetY; y < VoxelOffsetY + Extent; ++y)
					for (sint32 z = 0; z <= GroundTopZ; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());
		}

		NLPACS::UGlobalPosition farPosAtWorld(float worldX, float worldY)
		{
			// build the pair the way CDynGlobalRetriever::retrievePosition
			// keeps UGlobalPosition: the Estimation is SECTOR-LOCAL
			// (world - sector origin), not raw world coordinates
			NLPACS::UGlobalPosition pos;
			pos.InstanceId = TLoadingSector::s_worldPosToId((sint32)floor(worldX), (sint32)floor(worldY), 0);
			pos.LocalPosition.Surface = -1;
			pos.LocalPosition.Estimation = map.getLocalPosition(pos.InstanceId, NLMISC::CVectorD(worldX, worldY, 0));
			return pos;
		}
	};

	// fixture: the sheet-on-rise geometry of the live client failure, seen
	// from a sector with a NONZERO z origin (sector (21,-22,1): world origin
	// (672,-704,32) m). The estimation and the grounds are sector-local (the
	// slab top sits exactly on the sector bottom plane: stand z = 0.0 local),
	// while traceSegment returns hit voxels in GLOBAL voxel coords
	// (z = 64 + local). East of the start columns the ground rises one voxel
	// and the risen surface carries a partial-density Raw sheet (d33) at the
	// first body span height, like the generated surface band. Pre-fix,
	// hitTop was computed from the global voxel z — inflated by the whole
	// sector z origin (32 m) — and the sheet was misclassified as a wall:
	// phantom block on a gentle climb in every sector with z != 0 (found live
	// at sector (661,-1063,1), 2026-11-15). The overhang variant replaces the
	// sheet with a full body-height voxel to pin that real walls above the
	// auto-step zone still block in the fixed frame.
	struct CShiftedSectorMap
	{
		CDummyPager pager;
		CMapBase map;
		CDynGlobalRetriever retriever;

		static const sint32 SectorX = 21, SectorY = -22, SectorZ = 1;
		static const sint32 Ox = SectorX * TLoadingSector::SideSizeInVoxels; // 1344
		static const sint32 Oy = SectorY * TLoadingSector::SideSizeInVoxels; // -1408
		static const sint32 Oz = SectorZ * TLoadingSector::SideSizeInVoxels; // 64
		static const sint32 RiseRelX = 2; // first risen column, relative to Ox

		CShiftedSectorMap(bool overhang)
			: pager()
			, map()
			, retriever(nullptr, &map)
		{
			map.initMap(&pager, 64ull * 1024 * 1024);

			for (sint32 x = Ox; x < Ox + RiseRelX + 8; ++x)
				for (sint32 y = Oy; y < Oy + 4; ++y)
				{
					// common slab: its top face lands exactly on the sector
					// bottom plane (stand z = 0.0 local)
					for (sint32 z = Oz - 2; z < Oz; ++z)
						map.setVoxelAt(TVoxelPos(x, y, z), fullSolid());

					if (x < Ox + RiseRelX)
						continue;

					if (overhang)
					{
						// air gap, then a full voxel at the first body span
						// height: a real wall above the auto-step zone
						map.setVoxelAt(TVoxelPos(x, y, Oz), Voxel());
						map.setVoxelAt(TVoxelPos(x, y, Oz + 1), fullSolid());
					}
					else
					{
						// one-voxel rise topped by the partial surface sheet
						map.setVoxelAt(TVoxelPos(x, y, Oz), fullSolid());
						Voxel sheet = fullSolid();
						sheet.setDensity(33);
						map.setVoxelAt(TVoxelPos(x, y, Oz + 1), sheet);
					}
				}
		}

		static NLPACS::UGlobalPosition posAt(float x, float y, float z)
		{
			// the estimation is sector-local, like the runtime keeps it
			NLPACS::UGlobalPosition pos;
			pos.InstanceId = TLoadingSector::s_posToId(SectorX, SectorY, SectorZ);
			pos.LocalPosition.Surface = -1;
			pos.LocalPosition.Estimation = NLMISC::CVector(x, y, z);
			return pos;
		}
	};

TEST(DynworldMoveCollisionTest, PartialSurfaceSheetDoesNotPhantomBlock)
{
	CPartialSheetMap testMap;

	// ground walk (iso semantics): the surface is the threshold crossing
	// between the full-solid sample 3 and the sub-threshold 15% sheet above
	// it: 3 + (127.5 - 255) / (38 - 255) = 3.5876 voxels = 1.7938 m
	// (sample-at-integer render convention, docs/VoxelTerrainCollision.md
	// §8.4). Continuous, not floored.
	NLPACS::UGlobalPosition pos = CTestMap::posAt(8.f, 4.f);
	const float ground = testMap.retriever.getMeanHeight(pos);
	EXPECT_NEAR(1.7938f, ground, 0.001f);
	// stand the body on the real surface so the feet cell is the solid top
	pos.LocalPosition.Estimation.z = ground;

	// a flat sweep must not wall-block against the partial sheet voxel
	// sitting two voxels above the reported ground (the runtime shape that
	// fired wallBlocked on flat terrain in a client session)
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		pos,
		NLMISC::CVector(2.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, FarNegativeSectorGroundIsWhereTheSamplesIt)
{
	CFarSectorMap testMap;

	// the id/position roundtrip must land the voxel lookups exactly where
	// the world position says, whatever the sector-index side
	NLPACS::UGlobalPosition worldPos = testMap.farPosAtWorld(-100.3f, 90.7f);

	// flat ground at a far negative sector: the stand z is the full slab
	// surface (full sample 2 under air sample 3 crosses at 2.5 voxels),
	// like the near-origin reference
	EXPECT_FLOAT_EQ(1.25f, testMap.retriever.getMeanHeight(worldPos));

	// a flat sweep there stays free: the body sweep must never clip the
	// start column's own ground voxel through a mirrored sector cell
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		worldPos,
		NLMISC::CVector(2.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, GentleFullVoxelDownslopeIsNotPhantomBlocked)
{
	CTestMap testMap;

	// a one-voxel descent on FULL-density ground (the runtime shape that
	// regressed when ground was read one voxel low): the endpoint ground is
	// the dip surface 0.75 m while the start surface is 1.25 m — the descent
	// is walkable and the start column's own ground voxel must never be swept
	// as a wall
	NLPACS::UGlobalPosition startPos = CTestMap::posAt(8.f, 4.f); // z = 1.25
	NLPACS::UGlobalPosition endPos(startPos);
	endPos.LocalPosition.Estimation.x += 2.f; // world x = 10 m
	for (sint32 y = 0; y < ChunkSide; ++y)
		for (sint32 x = 20; x < ChunkSide; ++x)
			testMap.map.setVoxelAt(TVoxelPos(x, y, CTestMap::GroundTopZ), Voxel());

	// ground reads: 1.25 at the start, 0.75 in the dip (one voxel lower)
	EXPECT_FLOAT_EQ(1.25f, testMap.retriever.getMeanHeight(startPos));
	EXPECT_FLOAT_EQ(0.75f, testMap.retriever.getMeanHeight(endPos));

	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		startPos,
		NLMISC::CVector(2.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, OneMetreFaceBlocksARealisticTickMove)
{
	CBumpMap testMap(2);

	// a typical short per-tick move from the flat foot into the 1 m face
	// cell: the destination is a steep cell (> the walkable slope) -> blocked
	// at once instead of climbing it
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(11.3f, 4.f),
		NLMISC::CVector(0.4f, 0.f, 0.f),
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);

	// contact fires just before the end of the move, slide along the contour:
	// outward ground normal flattened to horizontal, facing -x
	EXPECT_NEAR(0.0, desc.ContactTime, 1e-5);
	EXPECT_NEAR(-1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
	EXPECT_EQ(-1, desc.ContactSurface.RetrieverInstanceId);
	EXPECT_EQ(-1, desc.ContactSurface.SurfaceId);
}

TEST(DynworldMoveCollisionTest, BodyOnASteepFaceIsFreeToMoveOut)
{
	CBumpMap testMap(2);

	// a body left standing on the face cell (x in [11.5, 12): the cell between
	// the last flat column and the plateau column) by an older build, a
	// teleport or a terrain edit. The blended ground there is 1.85 m on a ~63
	// degree cell, so the body is embedded in the solid and every direction is
	// "into a wall" from the sweep's point of view. Such an invalid position
	// must not be a trap: no move is blocked, so the body can walk out.
	// Entering the face from walkable ground stays refused
	// (OneMetreFaceBlocksARealisticTickMove, CliffFaceBlocksBeforeTheTeleportOnTop).
	//
	// CCollisionSurfaceTemp is ~384 KB (OChainLUT + SurfaceLUT), so a single
	// instance is shared: two of them overflow the default 1 MB thread stack.
	NLPACS::UGlobalPosition start = CTestMap::posAt(11.8f, 4.f);
	start.LocalPosition.Estimation.z = 1.85f;

	NLPACS::CCollisionSurfaceTemp cst;

	// down the face (west)
	const NLPACS::TCollisionSurfaceDescVector *down = testMap.retriever.testCylinderMove(
		start, NLMISC::CVector(-0.2f, 0.f, 0.f), 0.4f, cst);
	EXPECT_EQ(&cst.CollisionDescs, down);
	EXPECT_TRUE(down->empty());

	// up toward the plateau (east)
	const NLPACS::TCollisionSurfaceDescVector *up = testMap.retriever.testCylinderMove(
		start, NLMISC::CVector(0.2f, 0.f, 0.f), 0.4f, cst);
	EXPECT_EQ(&cst.CollisionDescs, up);
	EXPECT_TRUE(up->empty());
}

TEST(DynworldMoveCollisionTest, BodyOnATallFaceCanClimbOntoThePlateau)
{
	CStepMap testMap;

	// the live 2.4 m float shape: the body stands mid-face on a tall cliff
	// (the face cell ramps from the 1.25 m slab to the 10.25 m plateau), so its
	// blended ground is 6.65 m and the plateau above is 3.6 m higher. The step
	// rule would refuse that, and the plateau face would be a wall for the
	// sweep; an invalid start must bypass both, otherwise the body can never
	// leave the face.
	NLPACS::UGlobalPosition start = CTestMap::posAt(11.8f, 4.f);
	start.LocalPosition.Estimation.z = 6.65f;

	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		start, NLMISC::CVector(0.4f, 0.f, 0.f), 0.4f, cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	EXPECT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, CliffFaceBlocksBeforeTheTeleportOnTop)
{
	CStepMap testMap;

	// walk east from the flat foot into the plateau face cell: a 9 m rise over
	// the move. The destination is a steep cell -> blocked at once; the body
	// is never teleported onto the plateau top.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(11.3f, 4.f),
		NLMISC::CVector(0.4f, 0.f, 0.f),
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);

	EXPECT_NEAR(0.0, desc.ContactTime, 1e-5);
	EXPECT_NEAR(-1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
}

TEST(DynworldMoveCollisionTest, LedgeEdgeDoesNotTriggerAFreeFall)
{
	CStepMap testMap;

	// stand on the plateau top near its west edge and walk west off it:
	// a 9 m drop must be refused, the slide is pushed back east (the ground
	// gradient there is flat, so the normal falls back to opposing the move)
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(12.1f, 4.f),
		NLMISC::CVector(-0.4f, 0.f, 0.f),
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);

	EXPECT_NEAR(0.0, desc.ContactTime, 1e-5);
	EXPECT_NEAR(1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
}

TEST(DynworldMoveCollisionTest, VoidDestinationBlocksInsteadOfWalkingOnAir)
{
	CCliffLipMap testMap;

	// the slab ends at the lip; east of it the destination column has no iso
	// crossing at all (void). The old getMeanHeight fallback kept the caller's
	// z for such a column, so the ground delta was zero and the body walked
	// out over the visual edge on air. The move must be refused head-on at
	// contact time 0.
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(10.f, 4.f),
		NLMISC::CVector(2.5f, 0.f, 0.f), // destination voxel x = 25: void
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);
	EXPECT_NEAR(0.0, desc.ContactTime, 1e-5);
	EXPECT_NEAR(-1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
}

TEST(DynworldMoveCollisionTest, SubThresholdLipBandIsNotSupport)
{
	CCliffLipMap testMap;

	// land exactly on the lip column: its only content is a sub-threshold Raw
	// band (47) over the void, invisible in the mesh, so it must not support
	// the body either
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(10.f, 4.f),
		NLMISC::CVector(2.1f, 0.f, 0.f), // destination voxel x = 24.2: lip band
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	EXPECT_NEAR(0.0, firstDesc(cst).ContactTime, 1e-5);
}

TEST(DynworldMoveCollisionTest, BodyOverAVoidCanWalkBackOntoGround)
{
	CCliffLipMap testMap;

	// a body already past the lip (no ground under it, z kept by the
	// fallback) must stay free to walk back onto the slab: refusing the move
	// here would strand it in the air
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(12.5f, 4.f), // void column
		NLMISC::CVector(-1.f, 0.f, 0.f), // destination voxel x = 23: slab
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	EXPECT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, LiquidCurtainFreeWade)
{
	CLiquidCurtainMap testMap;

	// wade through the liquid curtain; the Raw wall behind (voxel x = 40,
	// world x = 20 m) stays beyond the move endpoints
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(14.f, 4.f),
		NLMISC::CVector(4.f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	EXPECT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, LiquidCurtainSolidBehindStillBlocks)
{
	CLiquidCurtainMap testMap;

	// even straight into the curtain for several metres stops only at the
	// solid wall behind it
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CTestMap::posAt(14.f, 4.f),
		NLMISC::CVector(9.f, 0.f, 0.f),
		0.4f,
		cst);

	// contact at the far Raw wall face: rendered face at world x = 19.75 m,
	// radius-0.4 leading ray starts at x = 14.4, t = (19.75 - 14.4) / 9
	ASSERT_EQ(1, descs->size());
	EXPECT_NEAR(5.35f / 9.f, descs->begin()->ContactTime, 1e-5);
}

TEST(DynworldMoveCollisionTest, OneVoxelRiseSheetInZShiftedSectorIsAutoStepped)
{
	CShiftedSectorMap testMap(false);

	// the ground reads agree within one frame: the flat slab (full samples
	// 62,63 under air 64) surfaces at 63.5 voxels = -0.25 local (sample-at-
	// integer convention) and the risen column stops on the iso crossing
	// between its full sample 64 and the d33 sheet above it, i.e.
	// 64 + (127.5 - 255) / (33 - 255) = 64.5743 voxels = 0.2872 local (one
	// cell up plus the marching-cubes residual, still a one-voxel rise)
	NLPACS::UGlobalPosition startPos = CShiftedSectorMap::posAt(0.f, 0.f, 0.f);
	NLPACS::UGlobalPosition endPos(startPos);
	endPos.LocalPosition.Estimation.x += 1.2f;
	EXPECT_FLOAT_EQ(-0.25f, testMap.retriever.getMeanHeight(startPos));
	EXPECT_NEAR(0.2872f, testMap.retriever.getMeanHeight(endPos), 0.001f);

	// the gentle climb is accepted. Iso semantics make the d33 sheet itself
	// non-blocking (sub-threshold, like the air the mesh shows above the
	// surface), so the body sweep at span 1 passes through it; and the
	// surface-top read for the risen column is in the sector-local frame
	// (pre-fix the hitTop was computed from the global voxel z, inflated by
	// the whole 32 m sector origin, and this move phantom-blocked).
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		startPos,
		NLMISC::CVector(1.2f, 0.f, 0.f),
		0.4f,
		cst);

	EXPECT_EQ(&cst.CollisionDescs, descs);
	ASSERT_TRUE(descs->empty());
}

TEST(DynworldMoveCollisionTest, BodyHeightWallInZShiftedSectorStillBlocks)
{
	CShiftedSectorMap testMap(true);

	// a full voxel at the first body span height with its top 0.75 local above
	// a -0.25 local ground (1.0 m above the feet) is beyond the auto-step zone:
	// still a wall once the hit is translated back into the sector frame
	// (guards the fix against an over-correction that would mute wall
	// detection in shifted sectors)
	NLPACS::CCollisionSurfaceTemp cst;
	const NLPACS::TCollisionSurfaceDescVector *descs = testMap.retriever.testCylinderMove(
		CShiftedSectorMap::posAt(0.f, 0.f, 0.f),
		NLMISC::CVector(1.2f, 0.f, 0.f),
		0.4f,
		cst);

	ASSERT_EQ(1, descs->size());
	const NLPACS::CCollisionSurfaceDesc &desc = firstDesc(cst);

	// the rendered wall face is at world x = 672.75 m (voxel 1345.5); the
	// radius-0.4 leading ray starts at x = 672.4, so t = 0.35 / 1.2
	EXPECT_NEAR(0.35f / 1.2f, desc.ContactTime, 1e-5);
	EXPECT_NEAR(-1.0, desc.ContactNormal.x, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.y, 1e-5);
	EXPECT_NEAR(0.0, desc.ContactNormal.z, 1e-9);
	EXPECT_EQ(-1, desc.ContactSurface.RetrieverInstanceId);
	EXPECT_EQ(-1, desc.ContactSurface.SurfaceId);
}

TEST(DynworldMoveCollisionTest, FloraPrimitiveBlockAddRemoveLifecycle)
{
	// GitHub issue #27 (plan D2/D3/D4): each plant instance adds its PACS
	// primitive block to the dyn move container (WI0, marked static at init)
	// and removes the primitives when the plant voxel is destroyed. Pin the
	// container-level lifecycle with a programmatically built block.

	CDynMoveContainer container(0.0, 0.0, 32.0, 32.0, 16, 16, 16.0, 2,
		NELPACS_DEFAULT_MAX_TEST_ITERATION, NELPACS_DEFAULT_OT_SIZE);

	// D4: the dyn container marks WI0 static at init, before any plant prim
	container.setAsStatic(0);

	// a plant collision block: two obstacle cylinders
	NLPACS::CPrimitiveBlock block;
	for (uint i = 0; i < 2; ++i)
	{
		NLPACS::CPrimitiveDesc desc;
		desc.Type = NLPACS::UMovePrimitive::_2DOrientedCylinder;
		desc.Length[0] = 0.3f; // radius
		desc.Length[1] = 0.3f;
		desc.Height = 2.0f;
		desc.Position = NLMISC::CVector(1.0f + float(i), 1.0f, 0.0f);
		block.Primitives.push_back(desc);
	}

	std::vector<NLPACS::UMovePrimitive *> added;
	container.addCollisionnablePrimitiveBlock(&block, 0, 1, &added,
		0.f, NLMISC::CVector(4.f, 4.f, 1.25f), true);

	ASSERT_EQ(block.Primitives.size(), added.size());

	// every primitive is registered in the container and carries its obstacle
	// flag (the D8 server-gating semantics rely on it)
	std::vector<const NLPACS::UMovePrimitive *> prims;
	container.getPrimitives(prims);
	ASSERT_EQ(added.size(), prims.size());
	for (NLPACS::UMovePrimitive *prim : added)
	{
		EXPECT_TRUE(std::find(prims.begin(), prims.end(), prim) != prims.end());
		EXPECT_TRUE(prim->getObstacle());
	}

	// removal unregisters and frees the primitives
	for (NLPACS::UMovePrimitive *prim : added)
		container.removePrimitive(prim);

	container.getPrimitives(prims);
	EXPECT_TRUE(prims.empty());
}
