// DynWorld - in-game map, capture side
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

#ifndef DYN_MINIMAP_CAPTURE_H
#define DYN_MINIMAP_CAPTURE_H

#include "nel/misc/bitmap.h"
#include "nel/misc/mutex.h"
#include "nel/misc/smart_ptr.h"
#include "nel/misc/types_nl.h"
#include "nel/misc/vector.h"

#include "game_share/dynworld/map_deferred_command_manager.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace NL3D
{
	class IDriver;
	class ITexture;
}

class CDynLandscape;
class CMinimapStoreWriteCommand;

// ***************************************************************************
/**
 * Orthographic top-down capture of the dyn terrain meshes into a store of
 * world-anchored tiles.
 *
 * The map is built by exploration: each tile the player visits (or whose
 * terrain meshes are (re)generated) is rendered once into its own texture,
 * keyed by its integer position in a fixed world grid (256 m, 512 px = 2
 * px/m, see docs/DynMinimap.md). Tiles never move and are
 * never re-centered, so the store accumulates into a persistent map of the
 * explored world instead of a snapshot of the surroundings.
 *
 * The imagery is produced by rendering the very meshes the world renders:
 * CDynLandscape::renderTopDown() reuses the landscape's material, textures and
 * shader path, so tiles, relief and player-made voxel edits show up without
 * any extra data pipeline.
 *
 * This class owns the tile textures, the queue/dirty state, the timing
 * readouts and the image dump (PNG or TGA, chosen by the file extension);
 * CDynLandscape owns the pass itself because it owns the shader/UBO/material
 * plumbing the pass must reuse.
 *
 * The capture runs on the render thread with a driver and a landscape at
 * hand, so it is pumped from the end of CDynLandscape::render().
 */
class CDynMinimapCapture
{
public:
	/// World grid: tile side in meters and in pixels (fixed; the texel density
	/// is TilePixels / TileMeters = 2 px/m). Changing either invalidates every
	/// stored tile and any future on-disk store.
	static const float TileMeters;
	static const uint TilePixels;
	/// Per-tile lod coverage mask resolution: one byte per cell, a cell spans
	/// TilePixels / LodMaskPixels = 4 px = 2 m. The mask holds the finest lod
	/// that rendered each cell of the stored image (255 = no content), so a
	/// later pass can refuse a coarser pixel over a finer stored one even when
	/// the pass mixes lods across the tile. It is session-local: a tile
	/// adopted from the disk store has no mask and falls back to the
	/// tile-level rule.
	static const uint LodMaskPixels;
	/// Alpha tag base the capture shader writes per pixel (lod N -> TagBase +
	/// N, see dyn_landscape_fp.glsl). 16 keeps the tag clear of the opaque
	/// alpha (255) that untagged pixels and the background carry.
	static const uint8 LodTagBase;

	CDynMinimapCapture();

	/// Capture the tile under the player on the next landscape render, bypassing
	/// the debounce. Optional file to dump after the pass (empty = no dump).
	void requestCapture();
	void requestCaptureToFile(const std::string& fileName);
	/// Capture a specific tile (debug), optionally dumping it.
	void requestTileCapture(sint32 tx, sint32 ty, const std::string& fileName);
	/// Write every stored tile as one image (debug: see the accumulated map
	/// without the UI). Processed on the next landscape render.
	void requestMontage(const std::string& fileName);

	/// Reveal the tiles around \a playerPos (player tile + reveal radius) that
	/// are not stored yet. Cheap while the player stays in the same tile.
	void revealAround(const NLMISC::CVector& playerPos);

	/// Mark every tile overlapping the world-space bounds stale (voxel edit,
	/// regenerated mesh, ...). \a worldMin/\a worldMax only need x/y to be
	/// meaningful; z is ignored.
	void markDirtyRect(const NLMISC::CVector& worldMin, const NLMISC::CVector& worldMax, const char* reason);

	/// Drop every stored tile (new world/session, debug). Tiles are rebuilt
	/// as the player explores. The on-disk store is kept and rescanned, unless
	/// clearStore() is used.
	void invalidateAll();

	/// Delete the on-disk store, then drop the tiles. `dyn_minimap clear`.
	void clearStore();

	/// Exploration-driven auto capture: on by default. The debug command can
	/// turn it off to isolate explicit captures.
	void setAuto(bool enable) { _Auto = enable; }
	bool isAuto() const { return _Auto; }
	/// True while tiles are queued or a forced capture is waiting.
	bool isDirty() const { return getQueuedTileCount() != 0 || _ForceCapture; }

	/// Reveal radius in tiles around the player tile (default 1 -> 3x3).
	void setRevealRadius(uint radius) { _RevealRadius = std::min(radius, 8u); }
	uint getRevealRadius() const { return _RevealRadius; }

	/// Minimum delay between two auto captures, in milliseconds.
	void setDebounceMs(uint ms) { _DebounceMs = ms; }
	uint getDebounceMs() const { return _DebounceMs; }

	/// Why the last capture ran (reveal/edit/edit-regen/command/...).
	const std::string& getLastCaptureReason() const { return _LastCaptureReason; }

	/// Number of known tiles (on disk or resident) and number still queued.
	uint getStoredTileCount() const { return (uint)_Tiles.size(); }
	uint getQueuedTileCount() const;
	/// Tiles waiting for their regen cooldown to expire (trailing-edge marks).
	uint getPendingRegenCount() const { return (uint)_PendingRegen.size(); }
	/// Number of tiles currently holding a GPU texture.
	uint getResidentTileCount() const;
	/// Wait (main thread) for the queued tile writes to reach the disk, so a
	/// normal quit never loses the images still in memory. No-op when nothing
	/// is pending. Used at landscape shutdown and by the debug commands.
	void flushStoreWrites();
	/// Texture of a resident tile, or null (used by the map view; the texture is
	/// a driver render target, not a CViewRenderer file texture).
	NL3D::ITexture* getTileTexture(sint32 tx, sint32 ty) const;
	/// Refresh a resident tile's last-use stamp (the map view calls it for the
	/// tiles it draws, so the LRU reaper evicts others first). No-op when the
	/// tile is not resident.
	void touchTile(sint32 tx, sint32 ty);
	/// Texture of a stored tile, loading it from the on-disk store when it was
	/// evicted. Null when the tile was never captured. Touches the tile's
	/// last-use stamp, so calling it every frame for the visible tiles keeps
	/// them resident.
	NL3D::ITexture* ensureTileLoaded(NL3D::IDriver& driver, sint32 tx, sint32 ty);
	/// Same, using the driver remembered by the last pump() (null before the
	/// first capture). Lets the map view load tiles without driver plumbing.
	NL3D::ITexture* ensureTileLoaded(sint32 tx, sint32 ty);
	/// Keys of every stored tile whose image is usable by a map view (captured
	/// and not blank; a blank tile has no image on disk yet).
	void getStoredTiles(std::vector<std::pair<sint32, sint32> >& dest) const;
	/// True when \a tx/\a ty is stored with a usable image (see getStoredTiles).
	bool isTileStored(sint32 tx, sint32 ty) const;
	/// True when the resident texture of \a tx/\a ty is a render target (GL
	/// bottom-up, south at V=0: the map view must flip V). False for a tile
	/// loaded from the store (upright image, north at V=0).
	bool isTileRenderTarget(sint32 tx, sint32 ty) const;
	/// Resident texture budget (see trimResidentTiles). The map view raises it
	/// while it is displayed; hard-capped so a stuck UI cannot exhaust memory.
	void setResidentBudget(uint budget);
	uint getResidentBudget() const { return _ResidentBudget; }
	/// Fog-of-war feather width in meters applied to the *view* textures at
	/// the explored border (0 keeps a hard content edge; void is still made
	/// transparent). The stored tile images keep their raw content: the
	/// feather is baked into the downscaled display copy as per-pixel alpha.
	/// Changing the width drops the resident view textures so the map redraws
	/// immediately.
	void setViewFadeMeters(uint meters);
	uint getViewFadeMeters() const { return _ViewFadeMeters; }
	/// Directory of the on-disk tile store (created on first use; empty until
	/// the shard is known). One PNG per tile, named `<tx>_<ty>.png`.
	const std::string& getStoreDir() const;
	/// Texture of the last captured tile (null until the first capture).
	NL3D::ITexture* getTexture() const { return _LastTexture; }

	/// Debug readouts.
	uint getCaptureCount() const { return _CaptureCount; }
	uint getEvictedTileCount() const { return _EvictedCount; }
	/// Store writes still queued for the writer thread, and how many it has
	/// completed since startup.
	uint getPendingStoreWrites() const;
	uint getStoreWriteCount() const;
	double getLastCaptureMs() const { return _LastCaptureMs; }
	uint getLastMeshCount() const { return _LastMeshCount; }
	sint32 getLastTileX() const { return _LastTileX; }
	sint32 getLastTileY() const { return _LastTileY; }
	const NLMISC::CVector& getLastCenter() const { return _LastCenter; }

	/// Run the pending capture, if any. Must be called on the render thread,
	/// with the landscape's vertex buffers unlocked. The driver state the
	/// pass changes is saved and restored around it.
	void pump(NL3D::IDriver& driver, CDynLandscape& landscape, const NLMISC::CVector& center);

private:
	/// The store write command (runs on the dyn world worker pool) needs the
	/// tile key and the write entry point.
	friend class CMinimapStoreWriteCommand;

	typedef std::pair<sint32, sint32> TTileKey;

	/// Capture queue classes, most important first in `pump()`: a player edit
	/// must show up immediately, a reveal fills the map as the player moves,
	/// and a terrain regen is only a background refresh (throttled per tile).
	enum EQueueClass
	{
		QueueRegen = 0,
		QueueReveal,
		QueueEdit,
		QueueClassCount
	};

	struct STile
	{
		STile() : LastUse(0), LastCapture(0), Captured(false), Blank(true), RenderTarget(false), BestLod(0) {}
		NLMISC::CSmartPtr<NL3D::ITexture> Texture;
		sint64 LastUse;
		sint64 LastCapture;	// when the image was last rendered (regen cooldown)
		bool Captured;	// a pass ran for this tile (its image is in the store)
		bool Blank;		// no resident mesh was found (retry when meshes arrive)
		bool RenderTarget;	// Texture is an offscreen target, not a loaded image
		/// Coarse content mask of the stored image (one byte per 2 m cell,
		/// non-zero = terrain). Empty until the image is decoded; kept when
		/// the texture is evicted because neighbours need it to feather their
		/// own view texture.
		std::vector<uint8> Coverage;
		/// Finest lod index of the stored image (0 = finest). Used as the
		/// tile-level fallback when LodMask is unavailable (tile adopted from
		/// disk, or evicted and reloaded), where it makes a coarse re-capture
		/// keep the stored image instead of degrading it.
		sint32 BestLod;
		/// Finest lod per 2 m cell of the stored image (see LodMaskPixels);
		/// empty when not known. Dropped with the texture on LRU eviction to
		/// keep the memory bounded.
		std::vector<uint8> LodMask;
	};

	/// Player position -> integer tile index (floor division).
	static TTileKey playerTile(const NLMISC::CVector& pos);
	/// Tile index -> world center of the tile.
	static NLMISC::CVector tileCenter(TTileKey key);

	/// Queue class of a dirty-mark reason string ("edit" → immediate, "reveal"
	/// → exploration fill, anything else → throttled background regen).
	static EQueueClass classOfReason(const std::string& reason);
	/// Queue a tile in \a cls unless it is already queued (or, for a background
	/// regen, unless its image is fresh enough). \a ignoreCooldown bypasses
	/// that freshness check (used when a capture was deferred, so the retry
	/// is not dropped while its image is young).
	void enqueue(TTileKey key, const char* reason, EQueueClass cls, bool ignoreCooldown = false);
	void dequeue(TTileKey key);

	/// (Re)allocate the tile texture on first use, or when the tile was
	/// evicted to a loaded image and must be rendered again.
	void ensureTileTexture(NL3D::IDriver& driver, TTileKey key, STile& tile);
	/// Render one tile into its texture; handles driver save/restore, stats,
	/// the store write and the optional dump. Returns false when the pass could
	/// not run (the tile stays queued for a retry).
	bool captureTile(NL3D::IDriver& driver, CDynLandscape& landscape, TTileKey key,
		const std::string& reason, const std::string& dumpFileName);

	/// Store file name of a tile (`<tx>_<ty>.png`).
	std::string tileFileName(TTileKey key) const;
	/// Read a tile image from the store into \a bitmap (upright). False when
	/// the tile has no file or the file cannot be decoded.
	bool loadTileBitmap(TTileKey key, NLMISC::CBitmap& bitmap) const;
	/// Composite \a image over the stored image of \a key. \a passLod is the
	/// per-pixel lod of the new pass, indexed `y * TilePixels + x` (empty when
	/// unavailable); the rule is per pixel: a stored pixel survives where the
	/// pass left background, and also where the stored pixel came from a
	/// *finer* lod than the pass pixel (the stored side is the per-cell mask,
	/// conservative). When \a passLod is empty the tile-level fallback
	/// applies: a pass whose finest lod (\a passFinestLod) is coarser than
	/// STile::BestLod keeps the whole stored content and only fills its
	/// background. Updates \a tile's LodMask/BestLod from the resulting image.
	/// \a changed is set when the composite differs from the stored image (the
	/// caller skips the re-encode otherwise). Returns true when a stored image
	/// was found and used.
	bool compositeOverStored(TTileKey key, NLMISC::CBitmap& image,
		const std::vector<uint8>& passLod, sint32 passFinestLod, STile& tile, bool& changed);

	/// Extract the capture shader's lod tag from \a image's alpha (TagBase+lod;
	/// see the landscape fragment stage), reset every alpha byte to opaque and
	/// return the per-pixel lod array (`y * TilePixels + x`, 255 = pixel not
	/// tagged). Returns false when no tag is found (the shader was not
	/// reloaded, or the pass drew nothing), leaving the caller on the
	/// tile-level fallback.
	bool takePassLod(NLMISC::CBitmap& image, std::vector<uint8>& passLod) const;

	/// Hand one tile image to the dyn world worker pool. The capture only pays
	/// the read-back: PNG encoding is ~100 ms and must not block the frame.
	void queueTileWrite(TTileKey key, const NLMISC::CBitmap& bitmap);
	/// Write one upright tile image into the store (temporary file + replace,
	/// so a crash never leaves a half-written tile behind). Runs on a worker
	/// thread, or on the caller when the queue is saturated.
	void writeTileToStore(TTileKey key, NLMISC::CBitmap& bitmap, uint generation) const;
	/// Worker entry point: write the image unless its store generation is gone.
	void executeTileWrite(TTileKey key, NLMISC::CBitmap& bitmap, uint generation);
	/// True while \a generation is still the current store generation.
	bool isStoreGeneration(uint generation) const;
	/// Discover the tiles already on disk. Runs once, when the shard is known.
	void scanStore();

	/// Reap the finished writes (main thread, every pump).
	void pollStoreWrites();

	/// Compose every stored tile into one north-up image and write it to
	/// \a fileName. The image is bounded (MaxMontagePixels per axis): when
	/// the explored area is wider, the tiles are downsampled by a power of
	/// two instead of being dropped.
	void dumpMontage(const std::string& fileName);

	/// Release the least-recently-used textures when the resident budget is
	/// exceeded. The tiles stay known (their image is on disk) and reload on
	/// demand.
	void trimResidentTiles();

	/// Drop the view textures of the four neighbours of \a key: one of them
	/// may have feathered its edge against the tile as void before this tile
	/// became stored.
	void invalidateNeighborViews(TTileKey key);
	/// Coarse content mask of \a key (one byte per 2 m cell, non-zero when
	/// the cell holds terrain), used to build the fog-of-war distance field.
	/// Tiles adopted from the disk store are decoded once, on demand, and the
	/// mask is cached in STile::Coverage. Null when the tile is not stored or
	/// its image cannot be decoded yet.
	const std::vector<uint8>* tileCoverage(TTileKey key);
	/// Create the display texture of a tile: downscale, make the void
	/// transparent, feather the content into the unexplored area (see
	/// fadeViewBorder), then upload. The source bitmap is never modified.
	NL3D::ITexture* makeViewTexture(NL3D::IDriver& driver,
		const NLMISC::CBitmap& bitmap, TTileKey key);
	/// Fog of war: alpha-fade the terrain content into the map background over
	/// _ViewFadeMeters, following the boundary of the explored content across
	/// tile edges (distance field built from the 3x3 coverage neighbourhood).
	void fadeViewBorder(NLMISC::CBitmap& view, TTileKey key);

	/// Driver of the last pump() (the render thread's driver); used by the
	/// driverless ensureTileLoaded() overload.
	NL3D::IDriver *_RenderDriver;

	std::map<TTileKey, STile> _Tiles;
	/// Pending captures, one queue per class (see EQueueClass); `pump()` drains
	/// the most important class first.
	std::deque<TTileKey> _Queues[QueueClassCount];
	/// Queued keys (prevents duplicates) and why each was queued.
	std::set<TTileKey> _Queued;
	std::map<TTileKey, std::string> _QueueReasons;
	/// When a capture was first deferred by the transition gate (see
	/// captureTile). A transition that never completes must not block a tile
	/// forever: past MaxCaptureDeferMs the capture runs anyway.
	std::map<TTileKey, sint64> _DeferStartTimes;
	/// Trailing-edge regen: regen marks dropped by the enqueue cooldown are
	/// re-armed here (key -> earliest eligible time) instead of being lost, so
	/// meshes generated shortly after a tile's capture still refresh it (a
	/// spawn in an ungenerated area otherwise freezes the tile at its first,
	/// partial image until something else re-marks it).
	std::map<TTileKey, sint64> _PendingRegen;

	/// On-disk store location (lazy: depends on the shard id) and whether the
	/// files already there have been listed. `_StoreDirShardId` remembers which
	/// shard the cached path was built for: a client that logs out and
	/// connects to another shard without restarting must not keep reading (and
	/// writing!) the previous shard's store.
	mutable std::string _StoreDir;
	mutable uint32 _StoreDirShardId;
	bool _StoreScanned;
	/// Tiles evicted from the resident set since startup (debug counter).
	uint _EvictedCount;

	/// Store writes handed to the dyn world worker pool and not reaped yet,
	/// one at most per tile (a re-capture of a tile whose write is still
	/// queued does not queue another encode; its image will be written by a
	/// later capture). `_StoreGeneration` is bumped by clearStore() so writes
	/// queued before the clear are dropped instead of resurrecting a deleted
	/// tile.
	mutable NLMISC::CUnfairMutex _StoreMutex;
	uint _StoreGeneration;
	uint _StoreWritesDone;
	std::map<TTileKey, TMapDeferredCommandHandle> _PendingStoreWrites;

	/// Forced capture (debug/command): the next pass captures \a _ForcedTile
	/// (or the player tile when _HaveForcedTile is false) immediately.
	bool _ForceCapture;
	bool _HaveForcedTile;
	TTileKey _ForcedTile;
	/// File to dump after the forced capture; empty = no dump.
	std::string _DumpFileName;
	/// Pending montage dump (empty = none), processed by pump().
	std::string _MontageFileName;

	/// Exploration lifecycle.
	bool _Auto;
	bool _HaveReveal;
	sint32 _LastRevealX;
	sint32 _LastRevealY;
	uint _RevealRadius;
	/// Player tile as of the last pump(): regen marks on it bypass the regen
	/// cooldown (the terrain under the player must not wait 10 s behind the
	/// trailing regen while travelling).
	TTileKey _PlayerTile;
	bool _HavePlayerTile;
	uint _ResidentBudget;
	/// Fog-of-war feather width in meters (see setViewFadeMeters).
	uint _ViewFadeMeters;

	std::string _LastCaptureReason;
	uint _DebounceMs;
	sint64 _LastCaptureTime;

	/// Last capture readouts.
	NL3D::ITexture* _LastTexture;
	uint _CaptureCount;
	double _LastCaptureMs;
	uint _LastMeshCount;
	sint32 _LastTileX;
	sint32 _LastTileY;
	NLMISC::CVector _LastCenter;
};

// ***************************************************************************
/// The client's single map capture state. Deliberately never destroyed:
/// it holds driver-owned textures and would otherwise have to outlive the
/// driver's own static teardown ordering.
CDynMinimapCapture& dynMinimapCapture();

#endif // DYN_MINIMAP_CAPTURE_H
