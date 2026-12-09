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

#include "stdpch.h"

#include "dynworld/minimap_capture.h"

#include "dynworld/dyn_landscape.h"
#include "dynworld/minimap_landmarks.h"
#include "dynworld/minimap_view.h"

#include "nel/3d/driver.h"
#include "nel/3d/texture.h"
#include "nel/3d/texture_mem.h"
#include "nel/3d/texture_offscreen.h"
#include "nel/3d/viewport.h"

#include "nel/misc/bitmap.h"
#include "nel/misc/command.h"
#include "nel/misc/common.h"
#include "nel/misc/file.h"
#include "nel/misc/matrix.h"
#include "nel/misc/mutex.h"
#include "nel/misc/path.h"
#include "nel/misc/rect.h"
#include "nel/misc/rgba.h"
#include "nel/misc/string_common.h"
#include "nel/misc/time_nl.h"

// ShardId identifies the world the dyn terrain belongs to: the tile store is
// kept per shard so two worlds never share imagery.
#include "net_manager.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <vector>

using namespace NLMISC;
using namespace NL3D;

const float CDynMinimapCapture::TileMeters = 256.f;
const uint CDynMinimapCapture::TilePixels = 512;
// 128 cells across a 512 px tile: one mask cell is 4 px = 2 m. The mask is
// conservative at the edges (the finest lod of any pixel in a cell wins), which
// can only over-protect a stored pixel, never degrade one.
const uint CDynMinimapCapture::LodMaskPixels = 128;
const uint8 CDynMinimapCapture::LodTagBase = 16;

// Store tiles are 512 px, but the map view is only a few hundred pixels wide
// even at the closest zoom, so a full-resolution texture is wasted memory. The
// view loads store images downscaled to this size (an exact /2 resample, the
// fast path): 256 KiB instead of 1 MiB per tile. That lets the resident budget
// cover a fully zoomed-out viewport (up to 17x17 tiles) inside the same memory
// cap. The debug dumps (montage, tile) still read the full-resolution PNGs.
static const uint ViewTilePixels = 256;

// Debug dumps written next to the client executable (its working directory).
// The writer follows the extension, so both formats are one argument away.
static const char *MinimapCaptureTgaFile = "minimap_capture.tga";
static const char *MinimapCapturePngFile = "minimap_capture.png";

// Fog planes pushed out of the landscape height range for the capture pass:
// the landscape fragment stage applies linear fog from fogParams without
// looking at the fog enable flag, so this is how the pass renders unfogged.
static const float MinimapFogStart = 1000000.f;
static const float MinimapFogEnd = 10000000.f;

// Safety cap for a single dirty rectangle (a coarse lod mesh can cover a lot
// of ground; a corrupt AABB must not queue the whole world).
static const sint32 MinimapMaxDirtyTilesPerAxis = 16;

// A background regen (mesh generation, lod transition) may not re-capture a
// tile whose image is younger than this: nearby transitions regenerate meshes
// several times a second, and without the cooldown the same few tiles were
// captured over and over until the store-write queue saturated and every
// capture fell back to an inline write. Voxel edits reach the map through the
// same path (an edit regenerates the sector mesh), so this is also the worst
// edit-to-map delay - the map is explicitly allowed to lag (freshness rule
// in docs/DynMinimap.md).
static const uint RegenCooldownMs = 10000;

// Store layout version. Bumping it (or changing the tile size/density) points
// the client at a fresh directory, so imagery produced by an older pass can
// never be mixed in.
static const char *MinimapStoreVersion = "v2";

// CFile::createDirectoryTree() reports the result of the last mkdir it ran, so
// it returns false when the tree already exists - the normal case from the
// second capture on. Check the directory instead of the return value.
static bool ensureStoreDirectory(const std::string& dir)
{
	CFile::createDirectoryTree(dir);
	return CFile::isDirectory(dir);
}

// ***************************************************************************
/**
 * One tile image on its way to the store. PNG encoding and the file replace run
 * on the dyn world's worker pool (CParallelTaskManager, through
 * CMapDeferredCommandManager), which already runs the terrain generation: the
 * map never adds a thread of its own and never blocks the render thread.
 */
class CMinimapStoreWriteCommand : public IMapDeferredCommand
{
public:
	CMinimapStoreWriteCommand(CDynMinimapCapture *owner, CDynMinimapCapture::TTileKey key,
		const NLMISC::CBitmap &image, uint generation)
		: _Owner(owner), _Key(key), _Generation(generation)
		, _SubmitTime(CTime::getLocalTime())
	{
		_Image = image;
	}

	void getName(std::string &result) const NL_OVERRIDE { result = "MinimapStoreWrite"; }

	/// Start after every terrain task (mesh generation uses
	/// getPriorityToPlayer() in [-1, 1], prefetch/cache tasks use -3; in
	/// CTaskManager the LOWEST value runs first): a map write must never delay
	/// terrain work. But a strict 1.1 starved while the player walked - terrain
	/// tasks keep arriving at higher priority, so the second live pass showed
	/// 24 pending writes with zero completions over 12 s, until the command cap
	/// forced inline writes back onto the render thread. CTaskManager re-queries
	/// getPriority() for every waiting task at each scheduling pass, so after
	/// WriteBoostDelayMs of waiting the priority drops ahead of all terrain
	/// work (-2, still behind the -3 prefetch tasks): terrain wins bursts, the
	/// write always drains within a few seconds.
	float getPriority() const NL_OVERRIDE
	{
		static const sint64 WriteBoostDelayMs = 3000;
		if (CTime::getLocalTime() - _SubmitTime < WriteBoostDelayMs)
			return 1.1f;
		return -2.f;
	}

	bool execute() NL_OVERRIDE
	{
		_Owner->executeTileWrite(_Key, _Image, _Generation);
		return true;
	}

private:
	CDynMinimapCapture *_Owner;
	CDynMinimapCapture::TTileKey _Key;
	NLMISC::CBitmap _Image;
	uint _Generation;
	sint64 _SubmitTime;
};

CDynMinimapCapture::CDynMinimapCapture()
	: _ForceCapture(false)
	, _HaveForcedTile(false)
	, _ForcedTile(0, 0)
	, _Auto(true)
	, _HaveReveal(false)
	, _LastRevealX(0)
	, _LastRevealY(0)
	, _RevealRadius(1)
	, _PlayerTile(0, 0)
	, _HavePlayerTile(false)
	, _ResidentBudget(16)
	, _ViewFadeMeters(256)
	, _RenderDriver(nullptr)
	, _StoreDirShardId(0)
	, _StoreScanned(false)
	, _EvictedCount(0)
	, _StoreGeneration(0)
	, _StoreWritesDone(0)
	, _DebounceMs(1000)
	, _LastCaptureTime(0)
	, _LastTexture(nullptr)
	, _CaptureCount(0)
	, _LastCaptureMs(0.0)
	, _LastMeshCount(0)
	, _LastTileX(0)
	, _LastTileY(0)
	, _LastCenter(CVector::Null)
{
}

CDynMinimapCapture::TTileKey CDynMinimapCapture::playerTile(const CVector& pos)
{
	return TTileKey(
		(sint32)std::floor(pos.x / TileMeters),
		(sint32)std::floor(pos.y / TileMeters));
}

CVector CDynMinimapCapture::tileCenter(TTileKey key)
{
	// double keeps the center exact at large world coordinates.
	const double x = (double(key.first) + 0.5) * double(TileMeters);
	const double y = (double(key.second) + 0.5) * double(TileMeters);
	return CVector((float)x, (float)y, 0.f);
}

CDynMinimapCapture::EQueueClass CDynMinimapCapture::classOfReason(const std::string& reason)
{
	if (reason == "edit")
		return QueueEdit;
	if (reason == "reveal")
		return QueueReveal;
	return QueueRegen;
}

void CDynMinimapCapture::enqueue(TTileKey key, const char* reason, EQueueClass cls, bool ignoreCooldown)
{
	if (!_Queued.insert(key).second)
		return;

	// Background regen only: a tile whose image is young enough is not
	// refreshed again yet (see RegenCooldownMs). Edits and reveals always
	// queue: an edit must reach the map, and a reveal of a missing/blank tile
	// is by definition not a fresh image. The mark is NOT lost: it is
	// re-armed in _PendingRegen (trailing edge), so pump() re-enqueues the
	// tile once its cooldown has expired. Dropping it instead would freeze a
	// tile captured early in a generation burst (spawn in an ungenerated
	// area) at its partial image: every later mesh marks it dirty within the
	// cooldown window, and nothing re-marks it once generation settles.
	// Exception: the tile under the player uses a much shorter refresh
	// interval (PlayerTileRefreshMs) — a traveller must not stare at a
	// blank/partial tile for the full cooldown while the terrain below them
	// is already generated. The queue dedupe + debounce still cap the rate.
	static const sint64 PlayerTileRefreshMs = 2000;
	if (!ignoreCooldown && cls == QueueRegen)
	{
		const bool playerTileFastPath = _HavePlayerTile && key == _PlayerTile;
		std::map<TTileKey, STile>::const_iterator it = _Tiles.find(key);
		if (it != _Tiles.end() && it->second.Captured && !it->second.Blank
			&& CTime::getLocalTime() - it->second.LastCapture
				< (playerTileFastPath ? PlayerTileRefreshMs : (sint64)RegenCooldownMs))
		{
			const sint64 eligible = playerTileFastPath
				? CTime::getLocalTime() + PlayerTileRefreshMs
				: it->second.LastCapture + (sint64)RegenCooldownMs;
			std::map<TTileKey, sint64>::iterator pendingIt = _PendingRegen.find(key);
			if (pendingIt == _PendingRegen.end())
				_PendingRegen.insert(std::make_pair(key, eligible));
			else if (eligible < pendingIt->second)
				pendingIt->second = eligible;
			_Queued.erase(key);
			return;
		}
	}

	_Queues[cls].push_back(key);
	_QueueReasons[key] = reason != nullptr ? reason : "auto";
}

void CDynMinimapCapture::dequeue(TTileKey key)
{
	if (_Queued.erase(key) == 0)
		return;
	for (uint cls = 0; cls < QueueClassCount; ++cls)
	{
		std::deque<TTileKey>& queue = _Queues[cls];
		for (std::deque<TTileKey>::iterator it = queue.begin(); it != queue.end(); ++it)
		{
			if (*it == key)
			{
				queue.erase(it);
				break;
			}
		}
	}
	_QueueReasons.erase(key);
}

void CDynMinimapCapture::revealAround(const CVector& playerPos)
{
	const TTileKey center = playerTile(playerPos);
	if (_HaveReveal && center.first == _LastRevealX && center.second == _LastRevealY)
		return;
	_HaveReveal = true;
	_LastRevealX = center.first;
	_LastRevealY = center.second;

	const sint32 radius = (sint32)_RevealRadius;
	for (sint32 dy = -radius; dy <= radius; ++dy)
	{
		for (sint32 dx = -radius; dx <= radius; ++dx)
		{
			const TTileKey key(center.first + dx, center.second + dy);
			std::map<TTileKey, STile>::const_iterator it = _Tiles.find(key);
			// Missing tiles are revealed; blank tiles are retried when the
			// player comes back (meshes may have been paged in since).
			if (it == _Tiles.end() || !it->second.Captured || it->second.Blank)
				enqueue(key, "reveal", QueueReveal);
		}
	}
}

void CDynMinimapCapture::markDirtyRect(const CVector& worldMin, const CVector& worldMax, const char* reason)
{
	float minX = std::min(worldMin.x, worldMax.x);
	float maxX = std::max(worldMin.x, worldMax.x);
	float minY = std::min(worldMin.y, worldMax.y);
	float maxY = std::max(worldMin.y, worldMax.y);

	sint32 tx0 = (sint32)std::floor(minX / TileMeters);
	sint32 tx1 = (sint32)std::floor(maxX / TileMeters);
	sint32 ty0 = (sint32)std::floor(minY / TileMeters);
	sint32 ty1 = (sint32)std::floor(maxY / TileMeters);

	// The max bound exactly on a tile border must not reveal the next tile
	// unless the geometry actually reaches into it (floor already does this
	// for the max side; this comment documents the inclusive test below).
	if (tx1 - tx0 > MinimapMaxDirtyTilesPerAxis)
	{
		// Keep the tiles nearest the min corner rather than looping the world.
		tx1 = tx0 + MinimapMaxDirtyTilesPerAxis;
		nlwarning("DYNMINI: dirty rect spans too many tiles on x, clamped");
	}
	if (ty1 - ty0 > MinimapMaxDirtyTilesPerAxis)
	{
		ty1 = ty0 + MinimapMaxDirtyTilesPerAxis;
		nlwarning("DYNMINI: dirty rect spans too many tiles on y, clamped");
	}

	for (sint32 ty = ty0; ty <= ty1; ++ty)
		for (sint32 tx = tx0; tx <= tx1; ++tx)
			enqueue(TTileKey(tx, ty), reason, classOfReason(reason));
}

void CDynMinimapCapture::invalidateAll()
{
	_Tiles.clear();
	for (uint cls = 0; cls < QueueClassCount; ++cls)
		_Queues[cls].clear();
	_Queued.clear();
	_QueueReasons.clear();
	_DeferStartTimes.clear();
	_PendingRegen.clear();
	_HaveReveal = false;
	_LastTexture = nullptr;
	_LastCaptureTime = 0;
	// The tiles on disk are kept: the next pump lists them again, so the map
	// survives a landscape reload (and a client restart).
	_StoreScanned = false;
	nlinfo("DYNMINI: tile store cleared (in memory), disk store kept");
}

const std::string& CDynMinimapCapture::getStoreDir() const
{
	// A client that logs out and connects to another shard keeps its process:
	// the cached path must follow the new shard id, or tiles and landmarks of
	// the previous world would be read and written under the new one.
	if (_StoreDir.empty() || _StoreDirShardId != ShardId)
	{
		// The shard id is part of the path and is only known after login: leave
		// the path unresolved until then instead of caching ".../0/".
		if (ShardId == 0)
			return _StoreDir;
		_StoreDirShardId = ShardId;
		// Store version, tile size and density are part of the path: changing
		// any of them starts a new store instead of reusing stale imagery.
		_StoreDir = CPath::standardizePath(CPath::getCurrentPath())
			+ "save/minimap/" + MinimapStoreVersion + "/"
			+ toString(TilePixels) + "px_" + toString((uint)TileMeters) + "m/"
			+ toString(ShardId) + "/";
	}
	return _StoreDir;
}

std::string CDynMinimapCapture::tileFileName(TTileKey key) const
{
	return toString(key.first) + "_" + toString(key.second) + ".png";
}

void CDynMinimapCapture::scanStore()
{
	// ShardId is only known after login: wait for it instead of listing the
	// wrong directory once and never retrying.
	if (ShardId == 0)
		return;
	_StoreScanned = true;

	const std::string dir = getStoreDir();
	if (!ensureStoreDirectory(dir))
	{
		nlwarning("DYNMINI: cannot create the tile store '%s'", dir.c_str());
		return;
	}

	// User landmarks live next to the tiles and follow the same shard gate:
	// they can only be loaded once ShardId (and therefore the directory) is
	// known.
	dynMinimapLandmarks().load(dir);

	std::vector<std::string> files;
	CPath::getPathContent(dir, false, false, true, files);
	uint found = 0;
	for (uint i = 0; i < files.size(); ++i)
	{
		std::string name = CFile::getFilename(files[i]);
		if (name.size() < 5 || NLMISC::toLower(name.substr(name.size() - 4)) != ".png")
			continue;
		name.resize(name.size() - 4);
		const std::string::size_type sep = name.find('_');
		if (sep == std::string::npos)
			continue;
		sint32 tx = 0, ty = 0;
		if (!fromString(name.substr(0, sep), tx) || !fromString(name.substr(sep + 1), ty))
			continue;

		STile& tile = _Tiles[TTileKey(tx, ty)];
		tile.Captured = true;
		tile.Blank = false;
		++found;
	}
	if (found > 0)
		nlinfo("DYNMINI: store '%s': %u tiles from a previous session", dir.c_str(), found);
}

bool CDynMinimapCapture::loadTileBitmap(TTileKey key, CBitmap& bitmap) const
{
	const std::string path = getStoreDir() + tileFileName(key);
	CIFile file;
	if (!file.open(path))
		return false;
	try
	{
		bitmap.load(file);
	}
	catch (const NLMISC::Exception& e)
	{
		nlwarning("DYNMINI: cannot decode '%s': %s", path.c_str(), e.what());
		bitmap.reset();
		return false;
	}
	file.close();
	if (bitmap.getWidth() != TilePixels || bitmap.getHeight() != TilePixels)
	{
		nlwarning("DYNMINI: '%s' is not a %u px tile", path.c_str(), TilePixels);
		bitmap.reset();
		return false;
	}
	if (bitmap.getPixelFormat() != CBitmap::RGBA)
		bitmap.convertToType(CBitmap::RGBA);
	return true;
}

/// The neutral background the capture pass clears with (opaque). Terrain
/// pixels never match it in practice, so it marks "no mesh rendered here".
static const uint8 MinimapBackgroundPixel[4] = { 26, 26, 30, 255 };

static bool isMinimapBackgroundPixel(const uint8 *px)
{
	return px[0] == MinimapBackgroundPixel[0]
		&& px[1] == MinimapBackgroundPixel[1]
		&& px[2] == MinimapBackgroundPixel[2]
		&& px[3] == MinimapBackgroundPixel[3];
}

/// Cheap scan that lets a full-coverage capture skip decoding the stored
/// image (no background pixel: nothing to composite over).
static bool hasMinimapBackgroundPixel(const CBitmap& bitmap)
{
	const uint8 *px = bitmap.getPixels().getPtr();
	const uint count = bitmap.getWidth() * bitmap.getHeight();
	for (uint i = 0; i < count; ++i, px += 4)
	{
		if (isMinimapBackgroundPixel(px))
			return true;
	}
	return false;
}

/// A store-loaded image texture: plain RGBA CTextureMem, clamp/linear. Used
/// both by ensureTileLoaded and by captures that must replace their render
/// target with a composited image.
static ITexture* makeStoreImageTexture(IDriver& driver, const CBitmap& bitmap)
{
	const uint32 byteCount = (uint32)bitmap.getWidth() * bitmap.getHeight() * 4;
	uint8 *pixels = new uint8[byteCount];
	memcpy(pixels, bitmap.getPixels().getPtr(), byteCount);
	CTextureMem *tex = new CTextureMem(pixels, byteCount, true, false,
		(uint)bitmap.getWidth(), (uint)bitmap.getHeight(), CBitmap::RGBA);
	tex->setFilterMode(ITexture::Linear, ITexture::LinearMipMapOff);
	tex->setWrapS(ITexture::Clamp);
	tex->setWrapT(ITexture::Clamp);
	driver.setupTexture(*tex);
	return tex;
}

// Coarse content mask per tile: one cell per 2 m (the store resolution is
// 2 px/m, so one cell is 4x4 source pixels). 16 KiB per tile, kept even when
// the display texture is evicted because neighbours need it to feather.
static const uint CoverageCells = 128;
static const float CoverageCellMeters =
	CDynMinimapCapture::TileMeters / (float)CoverageCells;

/// Fill \a coverage (CoverageCells²) from a full-size store image: a cell is
/// content when any of its 4x4 pixels is not the capture background. A
/// cropped read-back (window smaller than a tile) has no usable mask, so the
/// whole tile is marked content and never grows a spurious fog edge.
static void buildCoverage(const CBitmap& image, std::vector<uint8>& coverage)
{
	coverage.assign(CoverageCells * CoverageCells, 0);
	const uint size = CDynMinimapCapture::TilePixels;
	if (image.getWidth() != size || image.getHeight() != size)
	{
		std::fill(coverage.begin(), coverage.end(), (uint8)1);
		return;
	}
	const uint block = size / CoverageCells;
	const uint8 *px = image.getPixels().getPtr();
	for (uint cy = 0; cy < CoverageCells; ++cy)
	{
		for (uint cx = 0; cx < CoverageCells; ++cx)
		{
			bool content = false;
			for (uint y = 0; y < block && !content; ++y)
			{
				const uint8 *row = px + (((cy * block + y) * size) + cx * block) * 4;
				for (uint x = 0; x < block; ++x, row += 4)
				{
					if (!isMinimapBackgroundPixel(row))
					{
						content = true;
						break;
					}
				}
			}
			coverage[cy * CoverageCells + cx] = content ? 1 : 0;
		}
	}
}

/// Bilinear sample of a distance grid, edge-clamped.
static float sampleDistance(const std::vector<float>& dist, uint pw, uint ph,
	float x, float y)
{
	const float maxX = (float)pw - 1.f;
	const float maxY = (float)ph - 1.f;
	if (x < 0.f) x = 0.f;
	if (y < 0.f) y = 0.f;
	if (x > maxX) x = maxX;
	if (y > maxY) y = maxY;
	const uint x0 = (uint)x;
	const uint y0 = (uint)y;
	const uint x1 = std::min(x0 + 1, pw - 1);
	const uint y1 = std::min(y0 + 1, ph - 1);
	const float fx = x - (float)x0;
	const float fy = y - (float)y0;
	const float a = dist[y0 * pw + x0] * (1.f - fx) + dist[y0 * pw + x1] * fx;
	const float b = dist[y1 * pw + x0] * (1.f - fx) + dist[y1 * pw + x1] * fx;
	return a * (1.f - fy) + b * fy;
}

/// The display texture of a tile: makeStoreImageTexture downscaled to the
/// resolution the map view can actually show (see ViewTilePixels). Every
/// resident texture is created this way, so the resident set stays small: a
/// 512² render target (colour + depth) only lives for the duration of a
/// capture pass, and a wide viewport full of captured tiles cannot blow past
/// the memory cap.
NL3D::ITexture* CDynMinimapCapture::makeViewTexture(IDriver& driver,
	const CBitmap& bitmap, TTileKey key)
{
	CBitmap view = bitmap;
	if (view.getWidth() != ViewTilePixels || view.getHeight() != ViewTilePixels)
		view.resample((sint32)ViewTilePixels, (sint32)ViewTilePixels);
	// The fog and the void transparency live only in this display copy: the
	// store write is queued from `bitmap`, so the PNG keeps its raw content.
	fadeViewBorder(view, key);
	return makeStoreImageTexture(driver, view);
}

const std::vector<uint8>* CDynMinimapCapture::tileCoverage(TTileKey key)
{
	std::map<TTileKey, STile>::iterator it = _Tiles.find(key);
	if (it == _Tiles.end() || !it->second.Captured || it->second.Blank)
		return nullptr;
	if (it->second.Coverage.empty())
	{
		CBitmap bitmap;
		if (!loadTileBitmap(key, bitmap))
			return nullptr;	// still being written, or unreadable
		buildCoverage(bitmap, it->second.Coverage);
	}
	return &it->second.Coverage;
}

void CDynMinimapCapture::fadeViewBorder(CBitmap& view, TTileKey key)
{
	const uint width = view.getWidth();
	const uint height = view.getHeight();
	if (width == 0 || height == 0)
		return;

	const std::vector<uint8> *own = tileCoverage(key);
	std::vector<uint8> ownFallback;
	if (own == nullptr)
	{
		// Should not happen (the caller built the mask), but never draw a
		// tile with spurious transparency.
		ownFallback.assign(CoverageCells * CoverageCells, 1);
		own = &ownFallback;
	}

	uint8 *pixels = view.getPixels().getPtr();

	// Hard content edge (debug): void becomes transparent, no ramp.
	if (_ViewFadeMeters == 0)
	{
		for (uint y = 0; y < height; ++y)
		{
			uint8 *row = pixels + y * width * 4;
			const uint cy = std::min(CoverageCells - 1, y * CoverageCells / height);
			for (uint x = 0; x < width; ++x, row += 4)
			{
				const uint cx = std::min(CoverageCells - 1, x * CoverageCells / width);
				row[3] = (*own)[cy * CoverageCells + cx] ? 255 : 0;
			}
		}
		return;
	}

	// Distance field over the tile plus one tile on every side. The grid
	// starts as void, so a missing neighbour (unexplored area) is naturally
	// beyond the edge; a stored neighbour contributes its content mask, which
	// makes the ramp continue across the shared edge instead of restarting on
	// the tile rectangle.
	const uint fadeCells = std::min(CoverageCells,
		(uint)std::ceil((float)_ViewFadeMeters / CoverageCellMeters));
	const uint pad = fadeCells;
	const uint pw = CoverageCells + 2 * pad;
	const uint ph = pw;
	std::vector<uint8> coverage(pw * ph, 0);
	for (sint32 dy = -1; dy <= 1; ++dy)
	{
		for (sint32 dx = -1; dx <= 1; ++dx)
		{
			const std::vector<uint8> *cov =
				tileCoverage(TTileKey(key.first + dx, key.second + dy));
			if (cov == nullptr)
				continue;
			const sint32 dstX = (sint32)pad + dx * (sint32)CoverageCells;
			const sint32 dstY = (sint32)pad + dy * (sint32)CoverageCells;
			const sint32 sx0 = std::max<sint32>(0, -dstX);
			const sint32 sy0 = std::max<sint32>(0, -dstY);
			const sint32 sx1 = std::min<sint32>((sint32)CoverageCells, (sint32)pw - dstX);
			const sint32 sy1 = std::min<sint32>((sint32)CoverageCells, (sint32)ph - dstY);
			for (sint32 sy = sy0; sy < sy1; ++sy)
			{
				for (sint32 sx = sx0; sx < sx1; ++sx)
					coverage[(dstY + sy) * pw + (dstX + sx)] =
						(*cov)[sy * CoverageCells + sx];
			}
		}
	}

	// Distance to the nearest void cell (1-2-1 chamfer, distance in cells).
	const float Inf = 1e9f;
	std::vector<float> dist(pw * ph);
	for (uint i = 0; i < dist.size(); ++i)
		dist[i] = coverage[i] ? Inf : 0.f;
	const float diag = 1.41421356f;
	for (uint y = 0; y < ph; ++y)
	{
		for (uint x = 0; x < pw; ++x)
		{
			float &d = dist[y * pw + x];
			if (d == 0.f)
				continue;
			if (x > 0) d = std::min(d, dist[y * pw + x - 1] + 1.f);
			if (y > 0)
			{
				const uint up = (y - 1) * pw;
				d = std::min(d, dist[up + x] + 1.f);
				if (x > 0) d = std::min(d, dist[up + x - 1] + diag);
				if (x + 1 < pw) d = std::min(d, dist[up + x + 1] + diag);
			}
		}
	}
	for (sint32 y = (sint32)ph - 1; y >= 0; --y)
	{
		for (sint32 x = (sint32)pw - 1; x >= 0; --x)
		{
			float &d = dist[(uint)y * pw + (uint)x];
			if (d == 0.f)
				continue;
			if (x + 1 < (sint32)pw) d = std::min(d, dist[(uint)y * pw + (uint)x + 1] + 1.f);
			if (y + 1 < (sint32)ph)
			{
				const uint down = ((uint)y + 1) * pw;
				d = std::min(d, dist[down + (uint)x] + 1.f);
				if (x + 1 < (sint32)pw) d = std::min(d, dist[down + (uint)x + 1] + diag);
				if (x > 0) d = std::min(d, dist[down + (uint)x - 1] + diag);
			}
		}
	}
	// Soften the chamfer's directional ridges (two separable 1-2-1 passes),
	// then restore the void cells to zero so the blur cannot leak alpha into
	// the unexplored area.
	std::vector<float> tmp(dist.size());
	for (uint pass = 0; pass < 2; ++pass)
	{
		for (uint y = 0; y < ph; ++y)
		{
			for (uint x = 0; x < pw; ++x)
			{
				const float l = dist[y * pw + (x > 0 ? x - 1 : 0)];
				const float r = dist[y * pw + (x + 1 < pw ? x + 1 : pw - 1)];
				tmp[y * pw + x] = (l + 2.f * dist[y * pw + x] + r) * 0.25f;
			}
		}
		for (uint y = 0; y < ph; ++y)
		{
			const uint up = (y > 0 ? y - 1 : 0) * pw;
			const uint down = (y + 1 < ph ? y + 1 : ph - 1) * pw;
			for (uint x = 0; x < pw; ++x)
				dist[y * pw + x] = (tmp[up + x] + 2.f * tmp[y * pw + x] + tmp[down + x]) * 0.25f;
		}
	}
	for (uint i = 0; i < dist.size(); ++i)
	{
		if (!coverage[i])
			dist[i] = 0.f;
	}

	// Alpha-feather the content. Void pixels are forced transparent from the
	// tile's own mask; content fades over _ViewFadeMeters with a smoothstep so
	// the ramp starts and ends softly. Sampling the shared distance field
	// bilinearly keeps the ramp continuous across tile edges.
	const float fadeMeters = (float)_ViewFadeMeters;
	const float viewCells = (float)CoverageCells / (float)width;
	for (uint y = 0; y < height; ++y)
	{
		uint8 *row = pixels + y * width * 4;
		const uint cy = std::min(CoverageCells - 1, y * CoverageCells / height);
		// View pixel centers sit half a view pixel inside the cell scale; the
		// distance grid stores its values at cell centers (index + 0.5).
		const float sampleY = (float)y * viewCells - 0.25f + (float)pad;
		for (uint x = 0; x < width; ++x, row += 4)
		{
			const uint cx = std::min(CoverageCells - 1, x * CoverageCells / width);
			if ((*own)[cy * CoverageCells + cx] == 0)
			{
				row[3] = 0;
				continue;
			}
			const float sampleX = (float)x * viewCells - 0.25f + (float)pad;
			const float dMeters = sampleDistance(dist, pw, ph, sampleX, sampleY)
				* CoverageCellMeters;
			float t = dMeters / fadeMeters;
			if (t > 1.f) t = 1.f;
			const float f = t * t * (3.f - 2.f * t);
			row[3] = (uint8)(255.f * f + 0.5f);
		}
	}
}

bool CDynMinimapCapture::takePassLod(CBitmap& image, std::vector<uint8>& passLod) const
{
	passLod.clear();
	const uint width = image.getWidth();
	const uint height = image.getHeight();
	if (width == 0 || height == 0)
		return false;

	// Only a full-size tile can carry a usable mask, but the alpha reset must
	// run even on a cropped read-back (a small window) so the tag never leaks
	// into the stored image.
	const bool fullSize = (width == TilePixels && height == TilePixels);
	const uint pixelCount = width * height;
	std::vector<uint8> lods(fullSize ? pixelCount : 0, (uint8)255);
	uint8 *px = image.getPixels().getPtr();
	uint tagged = 0;
	for (uint i = 0; i < pixelCount; ++i, px += 4)
	{
		const uint8 tag = px[3];
		// The store, the view and the dumps are opaque: the tag is read here
		// and never leaves the capture path.
		px[3] = 255;
		if (fullSize && tag >= LodTagBase && tag < LodTagBase + LOD_COUNT)
		{
			++tagged;
			lods[i] = uint8(tag - LodTagBase);
		}
	}
	if (!fullSize || tagged == 0)
	{
		// Cropped read-back, or the capture shader did not tag its pixels (not
		// reloaded yet): the caller falls back to the tile-level rule.
		nldebug("DYNMINI: capture pass has no lod tag (cropped read-back or shader not reloaded?)");
		return false;
	}
	passLod.swap(lods);
	return true;
}

/// Downsample a per-pixel pass lod array (255 = no content) into the stored
/// per-cell mask: each cell keeps the finest (minimum) lod that covers it, so
/// the stored mask can only over-protect when the image is compared later.
static void buildLodMaskFromPass(const std::vector<uint8>& passLod,
	std::vector<uint8>& mask)
{
	const uint pixels = CDynMinimapCapture::TilePixels;
	const uint cells = CDynMinimapCapture::LodMaskPixels;
	mask.assign(cells * cells, (uint8)255);
	if (passLod.size() != pixels * pixels)
		return;
	const uint blockSize = pixels / cells;
	if (blockSize == 0 || blockSize * cells != pixels)
		return;
	for (uint y = 0; y < pixels; ++y)
	{
		const uint8 *row = &passLod[y * pixels];
		uint8 *cellRow = &mask[(y / blockSize) * cells];
		for (uint x = 0; x < pixels; ++x)
		{
			uint8 &cell = cellRow[x / blockSize];
			if (row[x] < cell)
				cell = row[x];
		}
	}
}

bool CDynMinimapCapture::compositeOverStored(TTileKey key, CBitmap& image,
	const std::vector<uint8>& passLod, sint32 passFinestLod, STile& tile, bool& changed)
{
	changed = false;
	CBitmap old;
	if (!loadTileBitmap(key, old))
	{
		// Expected for a tile that was never stored (first visit to an area):
		// the caller logs "holes kept" when this is the coverage-loss path.
		nldebug("DYNMINI: composite tile (%d, %d): no stored image to fill from",
			key.first, key.second);
		return false;
	}
	if (old.getWidth() != image.getWidth() || old.getHeight() != image.getHeight())
	{
		nlwarning("DYNMINI: composite tile (%d, %d): stored image %ux%u != pass %ux%u",
			key.first, key.second, old.getWidth(), old.getHeight(),
			image.getWidth(), image.getHeight());
		return false;
	}

	const uint maskCells = LodMaskPixels * LodMaskPixels;
	const uint pixelCount = TilePixels * TilePixels;
	const bool havePassLod = passLod.size() == pixelCount;
	const bool haveStoredMask = tile.LodMask.size() == maskCells;
	const uint blockSize = TilePixels / LodMaskPixels;
	const uint8 fallbackStoredLod = uint8(std::min<sint32>(LOD_COUNT - 1, std::max<sint32>(0, tile.BestLod)));
	const uint8 fallbackPassLod = uint8(std::min<sint32>(LOD_COUNT - 1, std::max<sint32>(0, passFinestLod)));

	std::vector<uint8> resultMask(maskCells, (uint8)255);
	uint8 *dst = image.getPixels().getPtr();
	const uint8 *src = old.getPixels().getPtr();
	uint passBackground = 0;
	uint filled = 0;	// stored pixel put back where the pass had background
	uint kept = 0;		// stored pixel kept because it is finer than the pass
	uint replaced = 0;	// pass pixel that replaces different stored content
	for (uint y = 0; y < TilePixels; ++y)
	{
		const uint maskRow = (y / blockSize) * LodMaskPixels;
		const uint pixelRow = y * TilePixels;
		for (uint x = 0; x < TilePixels; ++x, dst += 4, src += 4)
		{
			const uint cell = maskRow + x / blockSize;
			const bool dstBackground = isMinimapBackgroundPixel(dst);
			const bool srcBackground = isMinimapBackgroundPixel(src);
			uint8 newLod = 255;
			if (!dstBackground)
			{
				if (havePassLod)
					newLod = passLod[pixelRow + x];
				// Untagged content (shader not reloaded) falls back to the
				// pass's finest lod for the whole tile.
				if (newLod == 255)
					newLod = fallbackPassLod;
			}
			uint8 storedLod = 255;
			if (!srcBackground)
				storedLod = haveStoredMask ? tile.LodMask[cell] : fallbackStoredLod;

			uint8 resultLod;
			if (dstBackground)
			{
				++passBackground;
				if (!srcBackground)
				{
					// Hole in the new pass: the stored pixel survives.
					if (memcmp(dst, src, 4) != 0)
					{
						memcpy(dst, src, 4);
						changed = true;
					}
					++filled;
					resultLod = storedLod;
				}
				else
				{
					resultLod = 255;
				}
			}
			else if (!srcBackground && storedLod < newLod)
			{
				// A coarser pass must not replace a pixel captured at a finer
				// lod (the reported detail-loss path: a mixed-lod pass over a
				// stored fine tile).
				if (memcmp(dst, src, 4) != 0)
				{
					memcpy(dst, src, 4);
					changed = true;
				}
				++kept;
				resultLod = storedLod;
			}
			else
			{
				// New content wins here. It still changes the stored image:
				// over a stored pixel with different content, or over a
				// stored background pixel the store did not cover.
				if (!srcBackground)
				{
					++replaced;
					if (memcmp(dst, src, 4) != 0)
						changed = true;
				}
				else
				{
					changed = true;
				}
				resultLod = newLod;
			}
			if (resultLod < resultMask[cell])
				resultMask[cell] = resultLod;
		}
	}

	tile.LodMask.swap(resultMask);
	// Refresh the tile-level fallback used once this mask is dropped.
	uint8 best = 255;
	for (uint i = 0; i < maskCells; ++i)
		best = std::min(best, tile.LodMask[i]);
	if (best != 255)
		tile.BestLod = best;

	nlinfo("DYNMINI: composite tile (%d, %d): %s, pass background %u px (%.1f%%), filled %u, kept finer %u, replaced %u",
		key.first, key.second, havePassLod ? "per-pixel lod" : "tile-level lod",
		passBackground, 100.0 * passBackground / (TilePixels * TilePixels), filled, kept, replaced);
	return true;
}

void CDynMinimapCapture::writeTileToStore(TTileKey key, CBitmap& bitmap, uint generation) const
{
	if (bitmap.getWidth() != TilePixels || bitmap.getHeight() != TilePixels)
		return;

	const std::string dir = getStoreDir();
	if (dir.empty())
	{
		// Shard not known yet (pre-login): keep the image in memory only.
		return;
	}
	if (!ensureStoreDirectory(dir))
	{
		nlwarning("DYNMINI: cannot create the tile store '%s'", dir.c_str());
		return;
	}

	// Write to a temporary name and replace: a crash mid-write leaves the
	// previous tile in place rather than a truncated PNG.
	const std::string path = dir + tileFileName(key);
	std::string tempName;
	CFile::getTemporaryOutputFilename(path, tempName);
	COFile file;
	if (!file.open(tempName))
	{
		nlwarning("DYNMINI: cannot open '%s' for writing", tempName.c_str());
		return;
	}
	const bool ok = bitmap.writePNG(file, 32);
	file.close();
	if (!ok)
	{
		nlwarning("DYNMINI: cannot encode tile '%s'", tempName.c_str());
		CFile::deleteFile(tempName);
		return;
	}

	// A clear may have deleted the store while this image was being encoded:
	// do not bring the tile back.
	_StoreMutex.enter();
	const bool current = (generation == _StoreGeneration);
	_StoreMutex.leave();
	if (!current)
	{
		CFile::deleteFile(tempName);
		return;
	}

	if (!CFile::replaceFile(path, tempName))
	{
		nlwarning("DYNMINI: cannot replace tile '%s'", path.c_str());
		CFile::deleteFile(tempName);
	}
}

uint CDynMinimapCapture::getPendingStoreWrites() const
{
	return (uint)_PendingStoreWrites.size();
}

uint CDynMinimapCapture::getStoreWriteCount() const
{
	return _StoreWritesDone;
}

bool CDynMinimapCapture::isStoreGeneration(uint generation) const
{
	CAutoMutex<CUnfairMutex> lock(_StoreMutex);
	return generation == _StoreGeneration;
}

void CDynMinimapCapture::executeTileWrite(TTileKey key, CBitmap& bitmap, uint generation)
{
	// A clear may have deleted the store before this command ran: nothing to do.
	if (!isStoreGeneration(generation))
		return;
	writeTileToStore(key, bitmap, generation);
}

void CDynMinimapCapture::queueTileWrite(TTileKey key, const CBitmap& bitmap)
{
	if (bitmap.getWidth() != TilePixels || bitmap.getHeight() != TilePixels)
		return;

	// Resolve the store path here, on the render thread: a worker must never be
	// the first to build it (it is a lazily filled string member).
	(void)getStoreDir();

	// Reap the writes that finished since the last frame before queueing again.
	pollStoreWrites();

	uint generation = 0;
	{
		CAutoMutex<CUnfairMutex> lock(_StoreMutex);
		generation = _StoreGeneration;
	}

	// PNG encoding is ~100 ms per tile: hand the image to the dyn world worker
	// pool and keep the frame. At most one write per tile may be pending (a
	// re-capture of a tile whose write is still queued does not queue another
	// encode - the store then lags one capture behind for that tile at worst,
	// and the cap still bounds a stalled pool; past it the caller pays the
	// write, correctness first).
	static const uint MaxPendingWrites = 24;
	if (_PendingStoreWrites.size() >= MaxPendingWrites)
	{
		nlwarning("DYNMINI: store write queue full, writing tile (%d, %d) inline",
			key.first, key.second);
		CBitmap copy = bitmap;
		writeTileToStore(key, copy, generation);
		++_StoreWritesDone;
		return;
	}
	if (_PendingStoreWrites.find(key) != _PendingStoreWrites.end())
		return;

	CMinimapStoreWriteCommand *command = new CMinimapStoreWriteCommand(this, key, bitmap, generation);
	const TMapDeferredCommandHandle handle = CMapDeferredCommandManager::instance().addCommand(command);
	_PendingStoreWrites[key] = handle;
}

void CDynMinimapCapture::pollStoreWrites()
{
	if (_PendingStoreWrites.empty())
		return;

	std::vector<TTileKey> done;
	done.reserve(_PendingStoreWrites.size());
	for (std::map<TTileKey, TMapDeferredCommandHandle>::iterator it = _PendingStoreWrites.begin();
		it != _PendingStoreWrites.end(); ++it)
	{
		if (CMapDeferredCommandManager::instance().getCommand(it->second).isReady())
		{
			// The manager owns the command object: this deletes it.
			CMapDeferredCommandManager::instance().removeCommand(it->second);
			++_StoreWritesDone;
			done.push_back(it->first);
		}
	}
	for (uint i = 0; i < done.size(); ++i)
		_PendingStoreWrites.erase(done[i]);
}

void CDynMinimapCapture::flushStoreWrites()
{
	// Used before the store is deleted or composed, and at landscape shutdown:
	// wait for the worker pool instead of dropping the images (a queued image
	// only exists in memory until its write completes).
	const sint64 start = CTime::getLocalTime();
	const uint initial = getPendingStoreWrites();
	for (;;)
	{
		pollStoreWrites();
		if (_PendingStoreWrites.empty())
		{
			if (initial != 0)
				nlinfo("DYNMINI: flushed %u pending store writes in %u ms",
					initial, (uint)(CTime::getLocalTime() - start));
			return;
		}
		if (CTime::getLocalTime() - start > 5000)
		{
			nlwarning("DYNMINI: %u store writes still pending after 5 s, not waiting",
				(uint)_PendingStoreWrites.size());
			return;
		}
		nlSleep(2);
	}
}

void CDynMinimapCapture::clearStore()
{
	// Finish (or drop) the writes in flight before deleting the files: bump the
	// generation first so a command that has not run yet skips its encode and
	// one that is already encoding refuses to replace the deleted file.
	{
		CAutoMutex<CUnfairMutex> lock(_StoreMutex);
		++_StoreGeneration;
	}
	flushStoreWrites();

	if (!_StoreDir.empty())
	{
		std::vector<std::string> files;
		CPath::getPathContent(_StoreDir, false, false, true, files);
		uint removed = 0;
		for (uint i = 0; i < files.size(); ++i)
		{
			// User landmarks share the directory (see minimap_landmarks.h):
			// clearing the tile cache must not erase them.
			const std::string name = CFile::getFilename(files[i]);
			if (name.size() < 5 || NLMISC::toLower(name.substr(name.size() - 4)) != ".png")
				continue;
			if (CFile::deleteFile(files[i]))
				++removed;
		}
		nlinfo("DYNMINI: deleted %u tiles from '%s'", removed, _StoreDir.c_str());
	}
	invalidateAll();
}

NL3D::ITexture* CDynMinimapCapture::getTileTexture(sint32 tx, sint32 ty) const
{
	std::map<TTileKey, STile>::const_iterator it = _Tiles.find(TTileKey(tx, ty));
	if (it == _Tiles.end() || it->second.Texture.getPtr() == nullptr)
		return nullptr;
	return it->second.Texture;
}

void CDynMinimapCapture::touchTile(sint32 tx, sint32 ty)
{
	std::map<TTileKey, STile>::iterator it = _Tiles.find(TTileKey(tx, ty));
	if (it != _Tiles.end() && it->second.Texture.getPtr() != nullptr)
		it->second.LastUse = CTime::getLocalTime();
}

uint CDynMinimapCapture::getResidentTileCount() const
{
	uint count = 0;
	for (std::map<TTileKey, STile>::const_iterator it = _Tiles.begin(); it != _Tiles.end(); ++it)
	{
		if (it->second.Texture.getPtr() != nullptr)
			++count;
	}
	return count;
}

uint CDynMinimapCapture::getQueuedTileCount() const
{
	uint count = 0;
	for (uint cls = 0; cls < QueueClassCount; ++cls)
		count += (uint)_Queues[cls].size();
	return count;
}

void CDynMinimapCapture::getStoredTiles(std::vector<std::pair<sint32, sint32> >& dest) const
{
	dest.clear();
	dest.reserve(_Tiles.size());
	for (std::map<TTileKey, STile>::const_iterator it = _Tiles.begin(); it != _Tiles.end(); ++it)
	{
		if (it->second.Captured && !it->second.Blank)
			dest.push_back(it->first);
	}
}

bool CDynMinimapCapture::isTileStored(sint32 tx, sint32 ty) const
{
	std::map<TTileKey, STile>::const_iterator it = _Tiles.find(TTileKey(tx, ty));
	return it != _Tiles.end() && it->second.Captured && !it->second.Blank;
}

bool CDynMinimapCapture::isTileRenderTarget(sint32 tx, sint32 ty) const
{
	std::map<TTileKey, STile>::const_iterator it = _Tiles.find(TTileKey(tx, ty));
	return it != _Tiles.end() && it->second.RenderTarget;
}

void CDynMinimapCapture::invalidateNeighborViews(TTileKey key)
{
	static const sint32 ox[4] = { -1, 1, 0, 0 };
	static const sint32 oy[4] = { 0, 0, -1, 1 };
	for (uint i = 0; i < 4; ++i)
	{
		std::map<TTileKey, STile>::iterator it =
			_Tiles.find(TTileKey(key.first + ox[i], key.second + oy[i]));
		if (it == _Tiles.end() || it->second.Texture.getPtr() == nullptr)
			continue;
		// A render target is only alive during its capture pass, so a stored
		// neighbour is always a plain view texture here.
		if (it->second.RenderTarget)
			continue;
		it->second.Texture = nullptr;
	}
}

void CDynMinimapCapture::setViewFadeMeters(uint meters)
{
	// One tile is the widest ramp the coverage field can measure (2 m cells,
	// a one-tile pad); a malformed XML attribute must not wash the map out.
	const uint maxFade = (uint)CDynMinimapCapture::TileMeters;
	meters = std::min(meters, maxFade);
	if (meters == _ViewFadeMeters)
		return;
	_ViewFadeMeters = meters;

	// The feather is baked into the view textures: push every queued store
	// write first (a just-captured tile may not be on disk yet), then drop
	// the resident display copies so the next map draw rebuilds them.
	flushStoreWrites();
	for (std::map<TTileKey, STile>::iterator it = _Tiles.begin(); it != _Tiles.end(); ++it)
	{
		if (!it->second.RenderTarget)
			it->second.Texture = nullptr;
	}
	nlinfo("DYNMINI: view border fade %u m", _ViewFadeMeters);
}

void CDynMinimapCapture::setResidentBudget(uint budget)
{
	// Cap so a misbehaving UI cannot push the resident set past ~128 MiB.
	// Resident textures are ViewTilePixels^2 (256 KiB), so 512 tiles is
	// ~128 MiB; a 512 px render target (colour + depth) only lives for the
	// duration of a capture pass (captureTile swaps it for a view texture).
	static const uint MaxResidentBudget = 512;
	_ResidentBudget = std::max(1u, std::min(budget, MaxResidentBudget));
	trimResidentTiles();
}

NL3D::ITexture* CDynMinimapCapture::ensureTileLoaded(IDriver& driver, sint32 tx, sint32 ty)
{
	std::map<TTileKey, STile>::iterator it = _Tiles.find(TTileKey(tx, ty));
	if (it == _Tiles.end())
		return nullptr;
	if (it->second.Texture.getPtr() != nullptr)
	{
		// Touching the last-use stamp on every visit keeps the tiles the map
		// view is drawing ahead of the LRU reaper.
		it->second.LastUse = CTime::getLocalTime();
		return it->second.Texture;
	}

	CBitmap bitmap;
	if (!loadTileBitmap(it->first, bitmap))
		return nullptr;
	// A neighbour may have already built this tile's coverage to feather its
	// own edge: keep it instead of rescanning the image.
	if (it->second.Coverage.empty())
		buildCoverage(bitmap, it->second.Coverage);

	// Downscale for display (see makeViewTexture): the view never needs more
	// than its own pixel size, and the smaller texture lets many more tiles
	// stay resident at a wide zoom.
	it->second.Texture = makeViewTexture(driver, bitmap, it->first);
	it->second.RenderTarget = false;
	it->second.LastUse = CTime::getLocalTime();
	trimResidentTiles();
	return it->second.Texture;
}

NL3D::ITexture* CDynMinimapCapture::ensureTileLoaded(sint32 tx, sint32 ty)
{
	if (_RenderDriver == nullptr)
		return nullptr;
	return ensureTileLoaded(*_RenderDriver, tx, ty);
}

void CDynMinimapCapture::ensureTileTexture(IDriver& driver, TTileKey key, STile& tile)
{
	(void)key;
	if (tile.Texture.getPtr() != nullptr)
	{
		// A tile loaded from the store is a plain image: replace it with a
		// render target before drawing into it again.
		if (tile.RenderTarget)
			return;
		tile.Texture = nullptr;
	}

	CTextureOffscreen *tex = new CTextureOffscreen();
	tex->setNeedsDepthStencil(true);
	tex->setRenderTarget(true);
	tex->setReleasable(false);
	tex->resize((sint32)TilePixels, (sint32)TilePixels, CBitmap::RGBA);
	tex->setFilterMode(ITexture::Linear, ITexture::LinearMipMapOff);
	tex->setWrapS(ITexture::Clamp);
	tex->setWrapT(ITexture::Clamp);
	// Allocate the device texture up front so the first pass does not have to.
	driver.setupTexture(*tex);
	tile.Texture = tex;
	tile.RenderTarget = true;
}

void CDynMinimapCapture::trimResidentTiles()
{
	while (getResidentTileCount() > _ResidentBudget)
	{
		std::map<TTileKey, STile>::iterator lru = _Tiles.end();
		for (std::map<TTileKey, STile>::iterator it = _Tiles.begin(); it != _Tiles.end(); ++it)
		{
			if (it->second.Texture.getPtr() == nullptr)
				continue;
			// Never drop a tile that is still pending a capture.
			if (_Queued.find(it->first) != _Queued.end())
				continue;
			if (lru == _Tiles.end() || it->second.LastUse < lru->second.LastUse)
				lru = it;
		}
		if (lru == _Tiles.end())
			break;

		// Only the device copy goes away: the image stays in the store and is
		// reloaded on demand, so explored areas never disappear. The per-cell
		// lod mask is dropped too (see STile::LodMask); the tile-level
		// BestLod survives as the fallback once the tile is reloaded.
		if (lru->first.first == _LastTileX && lru->first.second == _LastTileY)
			_LastTexture = nullptr;
		lru->second.Texture = nullptr;
		lru->second.RenderTarget = false;
		lru->second.LodMask.clear();
		++_EvictedCount;
	}
}

/// Montage dumps keep every version: when \a fileName already exists (a
/// previous montage, or a viewer holding it open), pick the first free
/// `<base>_<n><ext>` next to it instead of overwriting. Explicit tile dumps
/// are not versioned: they are deliberate single captures of a known tile.
static std::string uniqueDumpFileName(const std::string& fileName)
{
	const std::string dir = CPath::standardizePath(CPath::getCurrentPath());
	if (!CFile::fileExists(dir + fileName))
		return fileName;

	const std::string::size_type dot = fileName.find_last_of('.');
	const std::string base = dot != std::string::npos ? fileName.substr(0, dot) : fileName;
	const std::string ext = dot != std::string::npos ? fileName.substr(dot) : std::string();
	for (uint n = 1; n < 1000; ++n)
	{
		const std::string candidate = base + "_" + toString(n) + ext;
		if (!CFile::fileExists(dir + candidate))
		{
			nlinfo("DYNMINI: '%s' exists, montage kept as '%s'", fileName.c_str(), candidate.c_str());
			return candidate;
		}
	}
	// 999 versions and still no free name: fall back to the requested name.
	return fileName;
}

static void writeBitmapToFile(CBitmap& bitmap, const std::string& fileName)
{
	const std::string path = CPath::standardizePath(CPath::getCurrentPath()) + fileName;
	COFile file;
	if (!file.open(path))
	{
		// 'w' truncates an existing file, so a failure here means the path
		// could not be created or is locked (e.g. open in an image viewer).
		nlwarning("DYNMINI: cannot open '%s' for writing (locked by another program?)", path.c_str());
		return;
	}

	// Format follows the extension: PNG (smaller, lossless, no converter
	// needed to view it) or TGA. Both are written from the same upright bitmap.
	const std::string lower = NLMISC::toLower(fileName);
	const bool png = lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".png") == 0;
	const bool ok = png ? bitmap.writePNG(file, 32) : bitmap.writeTGA(file, 32);
	file.close();
	if (!ok)
	{
		nlwarning("DYNMINI: cannot write '%s'", path.c_str());
		return;
	}
	nlinfo("DYNMINI: wrote %s (%ux%u)", path.c_str(), bitmap.getWidth(), bitmap.getHeight());
}

/// Read the bound tile render target back into \a bitmap, upright. The read is
/// clipped to the window by the driver, so a window smaller than the tile
/// would silently crop it: warn when that happens.
static bool readBackTile(IDriver& driver, CBitmap& bitmap)
{
	uint32 windowWidth = 0, windowHeight = 0;
	driver.getWindowSize(windowWidth, windowHeight);
	const uint size = std::min(CDynMinimapCapture::TilePixels,
		(uint)std::min(windowWidth, windowHeight));
	if (size < CDynMinimapCapture::TilePixels)
		nlwarning("DYNMINI: window %ux%u is smaller than the %u px tile, image is cropped",
			(uint)windowWidth, (uint)windowHeight, CDynMinimapCapture::TilePixels);

	CRect rect(0, 0, (sint32)size, (sint32)size);
	driver.getBufferPart(bitmap, rect);
	if (bitmap.getWidth() == 0 || bitmap.getHeight() == 0)
		return false;

	// getBufferPart() keeps the OpenGL bottom-up row order (getBuffer()
	// flips it), so flip before storing an upright image.
	bitmap.flipV();
	return true;
}

// Montage output is a debug overview of the whole explored area, so it must
// never silently drop tiles: when the area is larger than this (in pixels per
// axis), every tile is downsampled by a power of two instead. 4096 px is a
// 64 MiB RGBA bitmap - the PNG encode is happy with it and the result stays
// viewable.
static const sint32 MaxMontagePixels = 4096;
// Smallest per-tile size the montage will downsample to (32x more tiles than
// the 512 px store tiles across one axis).
static const sint32 MinMontageTilePixels = 16;

void CDynMinimapCapture::dumpMontage(const std::string& fileName)
{
	// The montage is composed from the PNGs on disk: finish the pending writes
	// first so the newest tiles are in it.
	flushStoreWrites();

	// Bounding box of the tiles that hold an image (resident or on disk).
	sint32 minX = 0, maxX = -1, minY = 0, maxY = -1;
	for (std::map<TTileKey, STile>::const_iterator it = _Tiles.begin(); it != _Tiles.end(); ++it)
	{
		if (!it->second.Captured)
			continue;
		if (maxX < minX)
		{
			minX = maxX = it->first.first;
			minY = maxY = it->first.second;
		}
		else
		{
			minX = std::min(minX, it->first.first);
			maxX = std::max(maxX, it->first.first);
			minY = std::min(minY, it->first.second);
			maxY = std::max(maxY, it->first.second);
		}
	}
	if (maxX < minX)
	{
		nlinfo("DYNMINI: montage: no stored tiles");
		return;
	}

	const sint32 tilesX = maxX - minX + 1;
	const sint32 tilesY = maxY - minY + 1;

	// Keep the image bounded by downsampling the tiles, never by dropping
	// them: trimming the span used to silently cut the explored area off at
	// 6x6 tiles. Halving keeps the resample on CBitmap's fast path.
	sint32 tilePixels = (sint32)TilePixels;
	while (tilePixels > MinMontageTilePixels
		&& std::max(tilesX, tilesY) * tilePixels > MaxMontagePixels)
	{
		tilePixels /= 2;
	}
	if (std::max(tilesX, tilesY) * tilePixels > MaxMontagePixels)
	{
		// Only reachable with an absurd span (e.g. a corrupt store filename
		// far from the explored area): do not allocate a huge bitmap, refuse
		// loudly instead of silently dropping tiles.
		nlwarning("DYNMINI: montage spans %dx%d tiles, still %dx%d px at the smallest tile size; dump skipped",
			tilesX, tilesY, tilesX * tilePixels, tilesY * tilePixels);
		return;
	}

	const uint32 width = (uint32)tilesX * tilePixels;
	const uint32 height = (uint32)tilesY * tilePixels;

	CBitmap montage;
	montage.resize(width, height, CBitmap::RGBA);
	uint8 *pixels = montage.getPixels().getPtr();
	for (uint32 i = 0; i < width * height; ++i)
	{
		pixels[i * 4 + 0] = 26;
		pixels[i * 4 + 1] = 26;
		pixels[i * 4 + 2] = 30;
		pixels[i * 4 + 3] = 255;
	}

	uint32 composed = 0;
	for (sint32 ty = minY; ty <= maxY; ++ty)
	{
		for (sint32 tx = minX; tx <= maxX; ++tx)
		{
			CBitmap tileBitmap;
			// Read from the store, not from the device: evicted tiles must
			// still show up in the montage.
			if (!loadTileBitmap(TTileKey(tx, ty), tileBitmap))
				continue;
			if (tilePixels != (sint32)TilePixels)
				tileBitmap.resample(tilePixels, tilePixels);

			// North up: the highest tile row goes to the top of the image.
			const sint32 dx = (tx - minX) * tilePixels;
			const sint32 dy = (maxY - ty) * tilePixels;
			if (!montage.blit(&tileBitmap, dx, dy))
				nlwarning("DYNMINI: montage blit failed at tile (%d, %d)", tx, ty);
			++composed;
		}
	}

	nlinfo("DYNMINI: montage %dx%d tiles (%u composed), %ux%u px (scale 1/%d)",
		tilesX, tilesY, composed, width, height,
		(sint32)TilePixels / tilePixels);
	writeBitmapToFile(montage, uniqueDumpFileName(fileName));
}

bool CDynMinimapCapture::captureTile(IDriver& driver, CDynLandscape& landscape, TTileKey key,
	const std::string& reason, const std::string& dumpFileName)
{
	const CVector center = tileCenter(key);

	// A capture must not run while a sector transition overlaps the tile: the
	// next mesh is already in the region list (for a same-lod swap it replaced
	// the previous entry) but its displayFactor is < 1, which renderTopDown
	// skips, so the pass would bake a hole into the image and into the store.
	// Stay queued instead (bypassing the regen cooldown, or the retry would be
	// dropped while its image is fresh): the capture runs once every
	// overlapping mesh is fully displayed, and the completed transition marks
	// the tile dirty again anyway. Forced captures ("command") run regardless:
	// the debug command asked for that tile explicitly.
	// Fail-safe: a transition that never completes (its sectors left the
	// generation radius before all their meshes were generated, so isReady()
	// never becomes true) would block the tile forever. Past
	// MaxCaptureDeferMs the capture runs anyway: the composite keeps the
	// stored image of a tile that has one, and the completed transition (if
	// it ever comes) marks the tile dirty for a clean refresh.
	static const uint MaxCaptureDeferMs = 10000;
	if (reason != "command")
	{
		std::map<TTileKey, sint64>::iterator deferIt = _DeferStartTimes.find(key);
		const sint64 now = CTime::getLocalTime();
		if (landscape.hasTransitioningMesh(center, TileMeters))
		{
			if (deferIt == _DeferStartTimes.end())
				deferIt = _DeferStartTimes.insert(std::make_pair(key, now)).first;
			if (now - deferIt->second < (sint64)MaxCaptureDeferMs)
			{
				enqueue(key, reason.c_str(), classOfReason(reason), true);
				return false;
			}
		}
		if (deferIt != _DeferStartTimes.end())
			_DeferStartTimes.erase(deferIt);
	}

	STile& tile = _Tiles[key];
	ensureTileTexture(driver, key, tile);
	if (tile.Texture.getPtr() == nullptr)
	{
		nlwarning("DYNMINI: no texture for tile (%d, %d), capture skipped", key.first, key.second);
		return false;
	}

	// State before the pass: a blank result must not clobber an image the
	// tile already has in the store.
	const bool hadImage = tile.Captured && !tile.Blank;

	// Save the driver state the pass is about to change. The view matrix is
	// restored through setupViewMatrixEx() with the camera position carried by
	// the saved inverse view matrix, so the traversal that keeps rendering
	// after the landscape gets its ZBuffer-precision state back too.
	ITexture *saveTarget = driver.getRenderTarget();
	CViewport saveViewport;
	driver.getViewport(saveViewport);
	CMatrix saveFrustum = driver.getFrustumMatrix();
	const CMatrix saveView = driver.getViewMatrix();
	const float saveFogStart = driver.getFogStart();
	const float saveFogEnd = driver.getFogEnd();
	const CRGBA saveFogColor = driver.getFogColor();

	const sint64 startMs = CTime::getLocalTime();
	bool rendered = false;
	bool haveImage = false;
	CBitmap image;
	sint32 passFinestLod = 0;
	// Outcome of the composite when one ran: the stored image was adopted as
	// the base, and the resulting image differs from what is on disk.
	bool composed = false;
	bool composedChanged = false;
	if (driver.setRenderTarget(tile.Texture, 0, 0, TilePixels, TilePixels))
	{
		CViewport fullViewport;
		fullViewport.initFullScreen();
		driver.setupViewport(fullViewport);

		// A top-down map must not be fogged by the landscape's own perspective
		// pass distance: the landscape fragment stage applies the linear fog
		// branch unconditionally from fogParams, so push the fog planes out of
		// reach instead of toggling the fog flag (which that shader ignores).
		driver.setupFog(MinimapFogStart, MinimapFogEnd, saveFogColor);
		// Deterministic pass start: keep all color channels writable (a pass
		// that disabled the mask and did not restore it would drop the draws;
		// later passes set the mask they need).
		driver.setColorMask(true, true, true, true);
		// Neutral background under the resident meshes (holes at the edge of
		// the loaded area); opaque so a map view can draw it as-is.
		driver.clear2D(CRGBA(26, 26, 30, 255));

		_LastMeshCount = landscape.renderTopDown(center, TileMeters, passFinestLod);
		rendered = true;

		// Read the tile back once: it is both the persistent image and the
		// optional debug dump.
		haveImage = readBackTile(driver, image);
		if (!haveImage)
			nlwarning("DYNMINI: read-back failed for tile (%d, %d)", key.first, key.second);
		else if (_LastMeshCount > 0)
		{
			// The capture shader tagged every pixel with the lod that drew it
			// (alpha = LodTagBase + lod; takePassLod reads it back and resets
			// alpha to opaque). The per-pixel tag is compared against the
			// tile's per-cell stored mask (finest lod per 2 m cell), so a pass
			// that mixes lods is protected pixel by pixel.
			std::vector<uint8> passLod;
			const bool havePassLod = takePassLod(image, passLod);

			const bool lostCoverage = hasMinimapBackgroundPixel(image);
			const uint maskCells = LodMaskPixels * LodMaskPixels;
			const bool haveStoredMask = tile.LodMask.size() == maskCells;
			const uint8 fallbackStoredLod = uint8(std::min<sint32>(LOD_COUNT - 1,
				std::max<sint32>(0, tile.BestLod)));

			// Does the pass put a coarser pixel over a stored pixel that came
			// from a finer lod? That is the reported detail-loss path: a
			// re-capture after walking away, where the pass as a whole still
			// reaches the finest lod somewhere in the tile but most of its
			// content is coarser. A tile-level comparison misses it.
			bool downgrade = false;
			if (hadImage)
			{
				if (havePassLod && haveStoredMask)
				{
					const uint blockSize = TilePixels / LodMaskPixels;
					for (uint y = 0; y < TilePixels && !downgrade; ++y)
					{
						const uint pixelRow = y * TilePixels;
						const uint maskRow = (y / blockSize) * LodMaskPixels;
						for (uint x = 0; x < TilePixels; ++x)
						{
							const uint8 passCell = passLod[pixelRow + x];
							if (passCell == 255)
								continue;
							const uint8 storedCell = tile.LodMask[maskRow + x / blockSize];
							if (storedCell != 255 && storedCell < passCell)
							{
								downgrade = true;
								break;
							}
						}
					}
				}
				else if (havePassLod)
				{
					// The tile has no per-cell mask (adopted from disk or
					// evicted): compare the exact pass pixels against the
					// tile-level hint. Fine when adopted (BestLod = 0), so a
					// coarse pass can never degrade the store.
					for (uint i = 0; i < TilePixels * TilePixels; ++i)
					{
						const uint8 passCell = passLod[i];
						if (passCell != 255 && fallbackStoredLod < passCell)
						{
							downgrade = true;
							break;
						}
					}
				}
				else if (passFinestLod > tile.BestLod)
				{
					// The shader did not tag the pass: tile-level rule.
					downgrade = true;
				}
			}

			// Never punch holes into an existing map: composite the pass over
			// the stored image so a pixel with no resident mesh keeps the
			// previously captured terrain (the player moved away and the far
			// corner left every lod generation radius, a transition is still
			// generating its coarser replacement, ...). The composite also
			// keeps a stored pixel that is finer than the pass pixel. It is
			// only worth the store decode when the pass lost coverage or can
			// degrade the store.
			//
			// The source of truth is the file on disk, not just the in-memory
			// store state: hadImage is false when the store has not been
			// adopted yet (a capture can race the store scan before ShardId
			// arrives), and trusting it would bake the pass background over a
			// valid image from a previous session. Only a tile with no image
			// at all keeps its background - the one path that can create a
			// holed tile.
			if (lostCoverage || downgrade)
			{
				composed = compositeOverStored(key, image, passLod, passFinestLod, tile, composedChanged);
				if (downgrade && !composed)
					nlinfo("DYNMINI: coarser pass (lod %d) and tile (%d, %d) has no stored image: %u meshes kept",
						passFinestLod, key.first, key.second, _LastMeshCount);
				else if (downgrade)
					nlinfo("DYNMINI: coarser pass (lod %d) for tile (%d, %d): stored content kept",
						passFinestLod, key.first, key.second);
				else if (!composed && lostCoverage)
					nlinfo("DYNMINI: pass lost coverage and tile (%d, %d) has no stored image: %u meshes only, holes kept",
						key.first, key.second, _LastMeshCount);
			}

			if (!composed)
			{
				// The pass is the new store content (no stored image, or no
				// re-composite was needed): its per-cell mask becomes the
				// tile's. When the shader did not tag the pass, keep any
				// existing mask (it can only over-protect, never degrade) and
				// keep the finer of the two lod hints.
				if (havePassLod)
				{
					std::vector<uint8> mask;
					buildLodMaskFromPass(passLod, mask);
					tile.LodMask.swap(mask);
				}
				tile.BestLod = hadImage ? std::min(tile.BestLod, passFinestLod)
					: passFinestLod;
			}

			// Blank passes are not stored: they carry no terrain and would
			// hide a valid image from a previous session. The tile stays
			// queued for a retry when its meshes arrive. The encode/write runs
			// on the store writer thread.
			//
			// A composite that left the stored image unchanged is not written
			// back either: the file it would replace is exactly what it
			// already holds.
			if (!composed || composedChanged)
				queueTileWrite(key, image);

			// Refresh the content mask the fog-of-war feather reads (own and
			// neighbours' view textures).
			buildCoverage(image, tile.Coverage);
		}
		if (haveImage && !dumpFileName.empty())
			writeBitmapToFile(image, dumpFileName);
	}
	else
	{
		nlwarning("DYNMINI: cannot bind the %ux%u render target, tile (%d, %d) skipped",
			TilePixels, TilePixels, key.first, key.second);
	}

	// Restore in reverse order: render target and viewport first (the read-back
	// above needed the capture target bound), then the camera/fog state.
	driver.setRenderTarget(saveTarget);
	driver.setupViewport(saveViewport);
	driver.setFrustumMatrix(saveFrustum);
	const CMatrix saveCamera = saveView.inverted();
	driver.setupViewMatrixEx(saveView, saveCamera.getPos());
	driver.setupFog(saveFogStart, saveFogEnd, saveFogColor);

	if (!rendered || (!haveImage && _LastMeshCount > 0))
	{
		// Keep the tile queued so the next frame retries instead of leaving a
		// permanently empty map.
		enqueue(key, reason.c_str(), classOfReason(reason));
		return false;
	}

	tile.Captured = true;
	_DeferStartTimes.erase(key);
	if (_LastMeshCount == 0 && hadImage)
	{
		// The tile's meshes are not resident right now (paging, lod
		// transition timing), but it already has an image in the store: keep
		// that image instead of blanking the tile out of the map view. The
		// render target now holds the neutral background, so release it and
		// let the view reload the store image; a later mesh generation marks
		// the tile dirty again for a real refresh.
		tile.Texture = nullptr;
		tile.RenderTarget = false;
		tile.Blank = false;
	}
	else
	{
		tile.Blank = (_LastMeshCount == 0);
		// The LodMask/BestLod of the resulting image were already set above:
		// by the composite (which merges the stored and pass masks), or from
		// the pass mask when the pass became the store content.
		// Swap the render target for the upright display texture the view
		// draws (see makeViewTexture). The RT is 512² + depth; keeping one per
		// captured tile would let a wide viewport full of captured tiles blow
		// past the memory cap. The composite (if any) is already in `image`,
		// and a later re-capture recreates the RT on demand.
		if (haveImage)
		{
			tile.Texture = makeViewTexture(driver, image, key);
			tile.RenderTarget = false;
		}
	}
	// A neighbour may have feathered its edge against this tile while it was
	// still unexplored: drop its display copy so the next draw rebuilds it
	// with the new stored neighbour (no seam across the shared edge).
	if (!tile.Blank)
		invalidateNeighborViews(key);
	tile.LastUse = CTime::getLocalTime();
	tile.LastCapture = CTime::getLocalTime();
	// The tile just got a fresh image covering every mesh resident at this
	// moment: the trailing marks parked while its cooldown ran are satisfied.
	_PendingRegen.erase(key);

	_LastCaptureMs = double(CTime::getLocalTime() - startMs);
	_LastTileX = key.first;
	_LastTileY = key.second;
	_LastCenter = center;
	_LastTexture = tile.Texture;
	_LastCaptureTime = CTime::getLocalTime();
	_LastCaptureReason = reason;
	++_CaptureCount;

	nlinfo("DYNMINI: capture #%u (%s): tile (%d, %d) %ux%u px, %.0f m, center (%.1f, %.1f), %u meshes, %.2f ms",
		_CaptureCount, reason.c_str(), key.first, key.second, TilePixels, TilePixels,
		TileMeters, center.x, center.y, _LastMeshCount, _LastCaptureMs);

	trimResidentTiles();
	return true;
}

void CDynMinimapCapture::pump(IDriver& driver, CDynLandscape& landscape, const CVector& center)
{
	// Remember the render driver for the driverless ensureTileLoaded() used by
	// the map view.
	_RenderDriver = &driver;

	// Reap the tile writes the dyn world worker pool finished since last frame.
	pollStoreWrites();

	// First pump after login/landscape load: adopt the tiles already on disk
	// before reveal decides what is missing (otherwise every startup would
	// re-capture the whole explored area).
	//
	// No capture may run before the store has been adopted: revealAround()
	// would queue every tile around the player as missing (the in-memory set
	// is empty after invalidateAll(), or at startup) and a pass that lost
	// coverage would see hadImage == false, so its background holes would be
	// baked into the PNG and *replace a valid image from a previous session*.
	// ShardId is only known after login (impulseShardId), and scanStore()
	// waits for it: keep the queues parked until then. Observed at spawn:
	// a capture ran milliseconds before SHARD_ID 901 arrived, overwrote a
	// full tile (86,-132) with a 14.5% background strip, and every later
	// capture composited over that hole so it never healed.
	if (!_StoreScanned)
	{
		scanStore();
		if (!_StoreScanned)
			return;
	}

	if (_Auto)
		revealAround(center);

	// Track the player tile for the enqueue fast path: regen marks on it
	// skip the cooldown, so terrain generated under the traveller shows up
	// within the debounce window instead of the full regen cooldown.
	{
		const TTileKey centerTile = playerTile(center);
		if (!_HavePlayerTile || !(centerTile == _PlayerTile))
		{
			_PlayerTile = centerTile;
			_HavePlayerTile = true;
		}
	}

	// Debug montage of everything stored: run before the capture work so it
	// reflects the current store even when no tile is queued.
	if (!_MontageFileName.empty())
	{
		const std::string file = _MontageFileName;
		_MontageFileName.clear();
		dumpMontage(file);
	}

	// Forced capture (debug command): bypass the debounce and capture a
	// specific tile (or the player tile) immediately, so `dyn_minimap png`
	// always dumps the expected tile.
	if (_ForceCapture)
	{
		_ForceCapture = false;
		const TTileKey key = _HaveForcedTile ? _ForcedTile : playerTile(center);
		_HaveForcedTile = false;
		dequeue(key);
		const std::string dump = _DumpFileName;
		_DumpFileName.clear();
		captureTile(driver, landscape, key, "command", dump);
		return;
	}

	// Trailing-edge regen: re-enqueue the tiles whose cooldown expired while
	// their late dirty marks were parked in _PendingRegen. enqueue() re-arms
	// any mark that is still too fresh (a capture may have run in between).
	if (!_PendingRegen.empty())
	{
		const sint64 now = CTime::getLocalTime();
		std::map<TTileKey, sint64>::iterator it = _PendingRegen.begin();
		while (it != _PendingRegen.end())
		{
			if (now >= it->second)
			{
				const TTileKey key = it->first;
				it = _PendingRegen.erase(it);
				enqueue(key, "regen", QueueRegen, false);
			}
			else
			{
				++it;
			}
		}
	}

	if (getQueuedTileCount() == 0)
		return;

	// Debounce: keep the queue intact and retry next frame, so paging storms
	// and edit bursts coalesce into one batch per window.
	if (CTime::getLocalTime() - _LastCaptureTime < (sint64)_DebounceMs)
		return;

	// Up to two tiles per window, most important class first (edit, reveal,
	// regen): a freshly paged-in neighbourhood appears without one second per
	// tile. A background regen stops the batch after one tile: its pass is
	// still a short hitch on the render thread, and the throttle below keeps
	// the regen rate down without starving edit/reveal responsiveness.
	// Regen tiles are also throttled per tile at enqueue time
	// (RegenCooldownMs), so a transition storm cannot fill the queue with the
	// same tiles.
	for (uint i = 0; i < 2 && getQueuedTileCount() > 0; ++i)
	{
		// First non-empty class, most important first.
		uint cls = QueueClassCount;
		for (uint c = 0; c < QueueClassCount; ++c)
		{
			if (!_Queues[c].empty())
			{
				cls = c;
				break;
			}
		}
		if (cls == QueueClassCount)
			break;

		const TTileKey key = _Queues[cls].front();
		_Queues[cls].pop_front();
		_Queued.erase(key);

		std::string reason = "auto";
		std::map<TTileKey, std::string>::iterator reasonIt = _QueueReasons.find(key);
		if (reasonIt != _QueueReasons.end())
		{
			reason = reasonIt->second;
			_QueueReasons.erase(reasonIt);
		}

		// A deferred capture (transition gate) must not consume the batch: it
		// was re-queued at the back, so the next tile of this or a more
		// important class still runs. A hard failure also just rotates the
		// queue (both cases retry on a later window).
		if (!captureTile(driver, landscape, key, reason, std::string()))
			continue;
		if (cls == QueueRegen)
			break;
	}
}

void CDynMinimapCapture::requestCapture()
{
	_HaveForcedTile = false;
	_DumpFileName.clear();
	_ForceCapture = true;
}

void CDynMinimapCapture::requestCaptureToFile(const std::string& fileName)
{
	_HaveForcedTile = false;
	_DumpFileName = fileName;
	_ForceCapture = true;
}

void CDynMinimapCapture::requestTileCapture(sint32 tx, sint32 ty, const std::string& fileName)
{
	_ForcedTile = TTileKey(tx, ty);
	_HaveForcedTile = true;
	_DumpFileName = fileName;
	_ForceCapture = true;
}

void CDynMinimapCapture::requestMontage(const std::string& fileName)
{
	_MontageFileName = fileName;
}

CDynMinimapCapture& dynMinimapCapture()
{
	static CDynMinimapCapture *capture = nullptr;
	if (capture == nullptr)
		capture = new CDynMinimapCapture();
	return *capture;
}

// ***************************************************************************
// Debug command. Registered from here rather than from interface_v3/commands.cpp
// so the dynworld headers (nel/3d scene side) stay out of the client command
// translation unit, following the other dyn_* probe commands.
NLMISC_COMMAND(dyn_minimap, "Capture/query the dyn terrain map tile store",
	"[state | capture | png [<file>] | tga [<file>] | tile <tx> <ty> [<file>] | "
	"montage [<file>] | reveal <radius> | auto [on|off] | debounce <ms> | border <m> | clear]")
{
	CDynMinimapCapture &capture = dynMinimapCapture();

	const std::string sub = args.empty() ? "state" : NLMISC::toLower(args[0]);

	if (sub == "auto" || sub == "debounce")
	{
		if (sub == "debounce")
		{
			uint ms = 0;
			if (args.size() < 2 || !fromString(args[1], ms))
			{
				nlinfo("DYNMINI: usage: dyn_minimap debounce <ms> (current %u)", capture.getDebounceMs());
				return true;
			}
			capture.setDebounceMs(ms);
			nlinfo("DYNMINI: auto capture debounce set to %u ms", capture.getDebounceMs());
			return true;
		}

		bool enable = !capture.isAuto();
		if (args.size() > 1)
		{
			const std::string value = NLMISC::toLower(args[1]);
			if (value == "on" || value == "1")
				enable = true;
			else if (value == "off" || value == "0")
				enable = false;
			else
			{
				nlinfo("DYNMINI: usage: dyn_minimap auto [on|off]");
				return true;
			}
		}
		capture.setAuto(enable);
		nlinfo("DYNMINI: auto capture %s (debounce %u ms)", capture.isAuto() ? "on" : "off", capture.getDebounceMs());
		return true;
	}

	if (sub == "reveal")
	{
		uint radius = 0;
		if (args.size() < 2 || !fromString(args[1], radius))
		{
			nlinfo("DYNMINI: usage: dyn_minimap reveal <radius tiles> (current %u)", capture.getRevealRadius());
			return true;
		}
		capture.setRevealRadius(radius);
		nlinfo("DYNMINI: reveal radius set to %u tiles", capture.getRevealRadius());
		return true;
	}

	if (sub == "border")
	{
		const sint32 current = (sint32)capture.getViewFadeMeters();
		if (args.size() < 2)
		{
			nlinfo("DYNMINI: border fade is %d m (usage: dyn_minimap border <m>, 0 disables)", current);
			return true;
		}
		sint32 meters = 0;
		if (!fromString(args[1], meters))
		{
			nlinfo("DYNMINI: usage: dyn_minimap border <m> (current %d)", current);
			return true;
		}
		capture.setViewFadeMeters((uint)std::max(0, meters));
		nlinfo("DYNMINI: border fade set to %u m", capture.getViewFadeMeters());
		return true;
	}

	if (sub == "clear")
	{
		capture.clearStore();
		return true;
	}

	if (sub == "montage")
	{
		const std::string file = args.size() > 1 ? args[1] : std::string("minimap_montage.png");
		capture.requestMontage(file);
		nlinfo("DYNMINI: montage requested -> %s", file.c_str());
		return true;
	}

	if (sub == "tile")
	{
		sint32 tx = 0, ty = 0;
		if (args.size() < 3 || !fromString(args[1], tx) || !fromString(args[2], ty))
		{
			nlinfo("DYNMINI: usage: dyn_minimap tile <tx> <ty> [<file>]");
			return true;
		}
		std::string file = args.size() > 3 ? args[3] : ("minimap_tile_" + toString(tx) + "_" + toString(ty) + ".png");
		if (!file.empty() && file.find('.') == std::string::npos)
			file += ".png";
		capture.requestTileCapture(tx, ty, file);
		nlinfo("DYNMINI: tile (%d, %d) capture requested -> %s", tx, ty, file.c_str());
		return true;
	}

	if (sub == "capture" || sub == "tga" || sub == "png")
	{
		extern bool IsInDynWorldSession;
		if (!IsInDynWorldSession)
		{
			nlinfo("DYNMINI: no dyn landscape (not in a dyn world session)");
			return true;
		}

		if (sub == "tga")
		{
			capture.requestCaptureToFile(args.size() > 1 ? args[1] : std::string(MinimapCaptureTgaFile));
			nlinfo("DYNMINI: capture + file requested -> %s", args.size() > 1 ? args[1].c_str() : MinimapCaptureTgaFile);
		}
		else if (sub == "png")
		{
			capture.requestCaptureToFile(args.size() > 1 ? args[1] : std::string(MinimapCapturePngFile));
			nlinfo("DYNMINI: capture + file requested -> %s", args.size() > 1 ? args[1].c_str() : MinimapCapturePngFile);
		}
		else
		{
			capture.requestCapture();
			nlinfo("DYNMINI: capture requested");
		}
		return true;
	}

	if (sub == "state")
	{
		const CVector &center = capture.getLastCenter();
		nlinfo("DYNMINI: state: tiles=%u resident=%u queued=%u pendingRegen=%u evicted=%u reveal=%u auto=%d debounce=%u ms forced=%d captures=%u "
			"writes=%u pending=%u "
			"lastReason=%s lastTile=(%d, %d) lastImage=%u px lastMeshes=%u lastMs=%.2f lastCenter=(%.1f, %.1f, %.1f) texture=%p",
			capture.getStoredTileCount(), capture.getResidentTileCount(), capture.getQueuedTileCount(),
			capture.getPendingRegenCount(), capture.getEvictedTileCount(), capture.getRevealRadius(),
			(int)capture.isAuto(), capture.getDebounceMs(), (int)capture.isDirty(),
			capture.getCaptureCount(), capture.getStoreWriteCount(), capture.getPendingStoreWrites(),
			capture.getLastCaptureReason().c_str(),
			capture.getLastTileX(), capture.getLastTileY(), CDynMinimapCapture::TilePixels,
			capture.getLastMeshCount(), capture.getLastCaptureMs(),
			center.x, center.y, center.z, capture.getTexture());
		nlinfo("DYNMINI: store: %s", capture.getStoreDir().empty() ? "(not resolved yet)" : capture.getStoreDir().c_str());
		nlinfo("DYNMINI: view: border fade %u m", capture.getViewFadeMeters());
		return true;
	}

	nlinfo("DYNMINI: usage: dyn_minimap [state | capture | png [<file>] | tga [<file>] | "
		"tile <tx> <ty> [<file>] | montage [<file>] | reveal <radius> | auto [on|off] | debounce <ms> | border <m> | clear]");
	return true;
}
