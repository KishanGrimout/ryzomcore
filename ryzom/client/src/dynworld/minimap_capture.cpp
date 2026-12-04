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

#include "nel/3d/driver.h"
#include "nel/3d/texture.h"
#include "nel/3d/texture_offscreen.h"
#include "nel/3d/viewport.h"

#include "nel/misc/bitmap.h"
#include "nel/misc/command.h"
#include "nel/misc/common.h"
#include "nel/misc/file.h"
#include "nel/misc/matrix.h"
#include "nel/misc/path.h"
#include "nel/misc/rect.h"
#include "nel/misc/rgba.h"
#include "nel/misc/string_common.h"
#include "nel/misc/time_nl.h"

#include <algorithm>
#include <cmath>

using namespace NLMISC;
using namespace NL3D;

const float CDynMinimapCapture::TileMeters = 256.f;
const uint CDynMinimapCapture::TilePixels = 512;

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

CDynMinimapCapture::CDynMinimapCapture()
	: _ForceCapture(false)
	, _HaveForcedTile(false)
	, _ForcedTile(0, 0)
	, _Auto(true)
	, _HaveReveal(false)
	, _LastRevealX(0)
	, _LastRevealY(0)
	, _RevealRadius(1)
	, _ResidentBudget(16)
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

void CDynMinimapCapture::enqueue(TTileKey key, const char* reason)
{
	if (!_Queued.insert(key).second)
		return;
	_Queue.push_back(key);
	_QueueReasons[key] = reason != nullptr ? reason : "auto";
}

void CDynMinimapCapture::dequeue(TTileKey key)
{
	if (_Queued.erase(key) == 0)
		return;
	for (std::deque<TTileKey>::iterator it = _Queue.begin(); it != _Queue.end(); ++it)
	{
		if (*it == key)
		{
			_Queue.erase(it);
			break;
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
				enqueue(key, "reveal");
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
			enqueue(TTileKey(tx, ty), reason);
}

void CDynMinimapCapture::invalidateAll()
{
	_Tiles.clear();
	_Queue.clear();
	_Queued.clear();
	_QueueReasons.clear();
	_HaveReveal = false;
	_LastTexture = nullptr;
	_LastCaptureTime = 0;
	nlinfo("DYNMINI: tile store cleared");
}

NL3D::ITexture* CDynMinimapCapture::getTileTexture(sint32 tx, sint32 ty) const
{
	std::map<TTileKey, STile>::const_iterator it = _Tiles.find(TTileKey(tx, ty));
	if (it == _Tiles.end() || it->second.Texture.getPtr() == nullptr)
		return nullptr;
	return it->second.Texture;
}

void CDynMinimapCapture::ensureTileTexture(IDriver& driver, TTileKey key, STile& tile)
{
	(void)key;
	if (tile.Texture.getPtr() != nullptr)
		return;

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
}

void CDynMinimapCapture::trimResidentTiles()
{
	while (_Tiles.size() > _ResidentBudget)
	{
		std::map<TTileKey, STile>::iterator lru = _Tiles.end();
		for (std::map<TTileKey, STile>::iterator it = _Tiles.begin(); it != _Tiles.end(); ++it)
		{
			// Never drop a tile that is still pending a capture.
			if (_Queued.find(it->first) != _Queued.end())
				continue;
			if (lru == _Tiles.end() || it->second.LastUse < lru->second.LastUse)
				lru = it;
		}
		if (lru == _Tiles.end())
			break;

		if (lru->first.first == _LastTileX && lru->first.second == _LastTileY)
			_LastTexture = nullptr;
		_Tiles.erase(lru);
	}
}

static void writeBitmapToFile(CBitmap& bitmap, const std::string& fileName)
{
	const std::string path = CPath::standardizePath(CPath::getCurrentPath()) + fileName;
	COFile file;
	if (!file.open(path))
	{
		nlwarning("DYNMINI: cannot open '%s' for writing", path.c_str());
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

void CDynMinimapCapture::dumpToFile(IDriver& driver, const std::string& fileName)
{
	// getBufferPart() clips to the window even though the pixels come from the
	// bound tile FBO: a window smaller than the tile would silently crop the
	// dump. Keep the read inside both and warn when that happens.
	uint32 windowWidth = 0, windowHeight = 0;
	driver.getWindowSize(windowWidth, windowHeight);
	const uint size = std::min(TilePixels, (uint)std::min(windowWidth, windowHeight));
	if (size < TilePixels)
		nlwarning("DYNMINI: window %ux%u is smaller than the %u px tile, dump is cropped",
			(uint)windowWidth, (uint)windowHeight, TilePixels);

	CBitmap bitmap;
	CRect rect(0, 0, (sint32)size, (sint32)size);
	driver.getBufferPart(bitmap, rect);
	if (bitmap.getWidth() == 0 || bitmap.getHeight() == 0)
	{
		nlwarning("DYNMINI: read-back failed for a %u px tile", TilePixels);
		return;
	}

	// getBufferPart() keeps the OpenGL bottom-up row order (getBuffer()
	// flips it), so flip before writing an upright image.
	bitmap.flipV();
	writeBitmapToFile(bitmap, fileName);
}

void CDynMinimapCapture::dumpMontage(IDriver& driver, const std::string& fileName)
{
	// Bounding box of the tiles that actually hold an image.
	sint32 minX = 0, maxX = -1, minY = 0, maxY = -1;
	for (std::map<TTileKey, STile>::const_iterator it = _Tiles.begin(); it != _Tiles.end(); ++it)
	{
		if (!it->second.Captured || it->second.Texture.getPtr() == nullptr)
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

	// Keep the image bounded: at most 6x6 tiles (3072 px), centered on the
	// last captured tile when the explored area is larger.
	const sint32 maxSpan = 6;
	if (maxX - minX + 1 > maxSpan)
	{
		const sint32 center = _CaptureCount > 0 ? _LastTileX : (minX + maxX) / 2;
		minX = std::max(minX, center - maxSpan / 2);
		maxX = std::min(maxX, minX + maxSpan - 1);
	}
	if (maxY - minY + 1 > maxSpan)
	{
		const sint32 center = _CaptureCount > 0 ? _LastTileY : (minY + maxY) / 2;
		minY = std::max(minY, center - maxSpan / 2);
		maxY = std::min(maxY, minY + maxSpan - 1);
	}

	const sint32 tilesX = maxX - minX + 1;
	const sint32 tilesY = maxY - minY + 1;
	const uint32 width = (uint32)tilesX * TilePixels;
	const uint32 height = (uint32)tilesY * TilePixels;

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

	ITexture *saveTarget = driver.getRenderTarget();
	CViewport saveViewport;
	driver.getViewport(saveViewport);
	uint32 composed = 0;
	for (sint32 ty = minY; ty <= maxY; ++ty)
	{
		for (sint32 tx = minX; tx <= maxX; ++tx)
		{
			std::map<TTileKey, STile>::const_iterator it = _Tiles.find(TTileKey(tx, ty));
			if (it == _Tiles.end() || !it->second.Captured || it->second.Texture.getPtr() == nullptr)
				continue;
			if (!driver.setRenderTarget(it->second.Texture, 0, 0, TilePixels, TilePixels))
				continue;

			CBitmap tileBitmap;
			CRect rect(0, 0, (sint32)TilePixels, (sint32)TilePixels);
			driver.getBufferPart(tileBitmap, rect);
			if (tileBitmap.getWidth() == 0 || tileBitmap.getHeight() == 0)
				continue;
			tileBitmap.flipV();

			// North up: the highest tile row goes to the top of the image.
			const sint32 dx = (tx - minX) * (sint32)TilePixels;
			const sint32 dy = (maxY - ty) * (sint32)TilePixels;
			montage.blit(&tileBitmap, dx, dy);
			++composed;
		}
	}
	driver.setRenderTarget(saveTarget);
	driver.setupViewport(saveViewport);

	nlinfo("DYNMINI: montage %dx%d tiles (%u composed), %ux%u px",
		tilesX, tilesY, composed, width, height);
	writeBitmapToFile(montage, fileName);
}

bool CDynMinimapCapture::captureTile(IDriver& driver, CDynLandscape& landscape, TTileKey key,
	const std::string& reason, const std::string& dumpFileName)
{
	STile& tile = _Tiles[key];
	ensureTileTexture(driver, key, tile);
	if (tile.Texture.getPtr() == nullptr)
	{
		nlwarning("DYNMINI: no texture for tile (%d, %d), capture skipped", key.first, key.second);
		return false;
	}

	const CVector center = tileCenter(key);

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

		_LastMeshCount = landscape.renderTopDown(center, TileMeters);
		rendered = true;

		if (!dumpFileName.empty())
			dumpToFile(driver, dumpFileName);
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

	if (!rendered)
	{
		// Keep the tile queued so the next frame retries instead of leaving a
		// permanently empty map.
		enqueue(key, reason.c_str());
		return false;
	}

	tile.Captured = true;
	tile.Blank = (_LastMeshCount == 0);
	tile.LastUse = CTime::getLocalTime();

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
	if (_Auto)
		revealAround(center);

	// Debug montage of everything stored: run before the capture work so it
	// reflects the current store even when no tile is queued.
	if (!_MontageFileName.empty())
	{
		const std::string file = _MontageFileName;
		_MontageFileName.clear();
		dumpMontage(driver, file);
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

	if (_Queue.empty())
		return;

	// Debounce: keep the queue intact and retry next frame, so paging storms
	// and edit bursts coalesce into one batch per window.
	if (CTime::getLocalTime() - _LastCaptureTime < (sint64)_DebounceMs)
		return;

	// Up to two tiles per window: a freshly paged-in neighbourhood appears
	// without one second per tile, while a batch stays ~20 ms once per second.
	for (uint i = 0; i < 2 && !_Queue.empty(); ++i)
	{
		const TTileKey key = _Queue.front();
		_Queue.pop_front();
		_Queued.erase(key);

		std::string reason = "auto";
		std::map<TTileKey, std::string>::iterator reasonIt = _QueueReasons.find(key);
		if (reasonIt != _QueueReasons.end())
		{
			reason = reasonIt->second;
			_QueueReasons.erase(reasonIt);
		}

		if (!captureTile(driver, landscape, key, reason, std::string()))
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
	"montage [<file>] | reveal <radius> | auto [on|off] | debounce <ms> | clear]")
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

	if (sub == "clear")
	{
		capture.invalidateAll();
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
		nlinfo("DYNMINI: state: tiles=%u queued=%u reveal=%u auto=%d debounce=%u ms forced=%d captures=%u lastReason=%s "
			"lastTile=(%d, %d) lastImage=%u px lastMeshes=%u lastMs=%.2f lastCenter=(%.1f, %.1f, %.1f) texture=%p",
			capture.getStoredTileCount(), capture.getQueuedTileCount(), capture.getRevealRadius(),
			(int)capture.isAuto(), capture.getDebounceMs(), (int)capture.isDirty(),
			capture.getCaptureCount(), capture.getLastCaptureReason().c_str(),
			capture.getLastTileX(), capture.getLastTileY(), CDynMinimapCapture::TilePixels,
			capture.getLastMeshCount(), capture.getLastCaptureMs(),
			center.x, center.y, center.z, capture.getTexture());
		return true;
	}

	nlinfo("DYNMINI: usage: dyn_minimap [state | capture | png [<file>] | tga [<file>] | "
		"tile <tx> <ty> [<file>] | montage [<file>] | reveal <radius> | auto [on|off] | debounce <ms> | clear]");
	return true;
}
