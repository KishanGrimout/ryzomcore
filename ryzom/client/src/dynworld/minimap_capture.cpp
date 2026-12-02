// DynWorld - in-game minimap, capture side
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

using namespace NLMISC;
using namespace NL3D;

// Default TGA written next to the client executable (its working directory).
static const char *MinimapCaptureFile = "minimap_capture.tga";

// Minimum / maximum sides accepted by the debug command; the effective image
// is also clamped to the window by the read-back path.
static const uint MinimapMinSize = 16;
static const uint MinimapMaxSize = 4096;
static const float MinimapMinExtent = 16.f;
static const float MinimapMaxExtent = 8192.f;

// Fog planes pushed out of the landscape height range for the capture pass:
// the landscape fragment stage applies linear fog from fogParams without
// looking at the fog enable flag, so this is how the pass renders unfogged.
static const float MinimapFogStart = 1000000.f;
static const float MinimapFogEnd = 10000000.f;

CDynMinimapCapture::CDynMinimapCapture()
	: _Size(1024)
	, _Extent(512.f)
	, _Pending(false)
	, _AllocatedSize(0)
	, _CaptureCount(0)
	, _LastCaptureMs(0.0)
	, _LastMeshCount(0)
	, _LastImageSize(0)
	, _LastCenter(CVector::Null)
{
}

void CDynMinimapCapture::requestCapture()
{
	_DumpFileName.clear();
	_Pending = true;
}

void CDynMinimapCapture::requestCaptureToFile(const std::string& fileName)
{
	_DumpFileName = fileName;
	_Pending = true;
}

void CDynMinimapCapture::setSize(uint size)
{
	_Size = std::min(std::max(size, MinimapMinSize), MinimapMaxSize);
}

void CDynMinimapCapture::setExtent(float extent)
{
	_Extent = std::min(std::max(extent, MinimapMinExtent), MinimapMaxExtent);
}

void CDynMinimapCapture::ensureRenderTarget(IDriver& driver, uint size)
{
	if (_Texture.getPtr() != nullptr && _AllocatedSize == size)
		return;

	CTextureOffscreen *tex = new CTextureOffscreen();
	tex->setNeedsDepthStencil(true);
	tex->setRenderTarget(true);
	tex->setReleasable(false);
	tex->resize((sint32)size, (sint32)size, CBitmap::RGBA);
	tex->setFilterMode(ITexture::Linear, ITexture::LinearMipMapOff);
	tex->setWrapS(ITexture::Clamp);
	tex->setWrapT(ITexture::Clamp);
	// Allocate the device texture up front so the first pass does not have to.
	driver.setupTexture(*tex);

	_Texture = tex;
	_AllocatedSize = size;
	nlinfo("DYNMINI: render target %ux%u created", size, size);
}

void CDynMinimapCapture::dumpToFile(IDriver& driver, uint size, const std::string& fileName)
{
	CBitmap bitmap;
	CRect rect(0, 0, (sint32)size, (sint32)size);
	driver.getBufferPart(bitmap, rect);
	if (bitmap.getWidth() == 0 || bitmap.getHeight() == 0)
	{
		nlwarning("DYNMINI: read-back failed for a %u px capture", size);
		return;
	}

	// getBufferPart() keeps the OpenGL bottom-up row order (getBuffer()
	// flips it), so flip before writing an upright TGA.
	bitmap.flipV();

	const std::string path = CPath::standardizePath(CPath::getCurrentPath()) + fileName;
	COFile file;
	if (!file.open(path))
	{
		nlwarning("DYNMINI: cannot open '%s' for writing", path.c_str());
		return;
	}
	bitmap.writeTGA(file, 32);
	file.close();
	nlinfo("DYNMINI: wrote %s (%ux%u)", path.c_str(), bitmap.getWidth(), bitmap.getHeight());
}

void CDynMinimapCapture::pump(IDriver& driver, CDynLandscape& landscape, const CVector& center)
{
	if (!_Pending)
		return;
	_Pending = false;

	// The read-back is clipped to the window rectangle, so a capture larger
	// than the window would silently come back cropped: clamp up front and
	// keep the image square (the projection is square too).
	uint32 windowWidth = 0, windowHeight = 0;
	driver.getWindowSize(windowWidth, windowHeight);
	const uint size = std::min(_Size, (uint)std::min(windowWidth, windowHeight));
	if (size < MinimapMinSize)
	{
		nlinfo("DYNMINI: capture skipped, window too small (%ux%u)", (uint)windowWidth, (uint)windowHeight);
		return;
	}

	ensureRenderTarget(driver, size);
	if (_Texture.getPtr() == nullptr)
	{
		nlwarning("DYNMINI: no render target, capture skipped");
		return;
	}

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
	if (driver.setRenderTarget(_Texture, 0, 0, size, size))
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
		// the loaded area); opaque so a UI quad can draw it as-is.
		driver.clear2D(CRGBA(26, 26, 30, 255));

		_LastMeshCount = landscape.renderTopDown(center, _Extent);
		rendered = true;

		if (!_DumpFileName.empty())
			dumpToFile(driver, size, _DumpFileName);
	}
	else
	{
		nlwarning("DYNMINI: cannot bind the %ux%u render target, capture skipped", size, size);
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
		return;

	_LastCaptureMs = double(CTime::getLocalTime() - startMs);
	_LastImageSize = size;
	_LastCenter = center;
	++_CaptureCount;

	nlinfo("DYNMINI: capture #%u: %ux%u px, %.0f m square at (%.1f, %.1f, %.1f), %u meshes, %.2f ms",
		_CaptureCount, size, size, _Extent, center.x, center.y, center.z, _LastMeshCount, _LastCaptureMs);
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
NLMISC_COMMAND(dyn_minimap, "Capture the dyn terrain top-down into the minimap render target",
	"[state | capture [<extent>] | tga [<extent>] | size <px> | extent <m>]")
{
	CDynMinimapCapture &capture = dynMinimapCapture();

	const std::string sub = args.empty() ? "state" : NLMISC::toLower(args[0]);

	if (sub == "size")
	{
		uint size = 0;
		if (args.size() < 2 || !fromString(args[1], size) || size < MinimapMinSize || size > MinimapMaxSize)
		{
			nlinfo("DYNMINI: usage: dyn_minimap size <px> (%u..%u)", MinimapMinSize, MinimapMaxSize);
			return true;
		}
		capture.setSize(size);
		nlinfo("DYNMINI: capture size set to %u px (window permitting)", capture.getSize());
		return true;
	}

	if (sub == "extent")
	{
		float extent = 0.f;
		if (args.size() < 2 || !fromString(args[1], extent) || extent < MinimapMinExtent)
		{
			nlinfo("DYNMINI: usage: dyn_minimap extent <m> (>= %.0f)", MinimapMinExtent);
			return true;
		}
		capture.setExtent(extent);
		nlinfo("DYNMINI: capture extent set to %.0f m", capture.getExtent());
		return true;
	}

	if (sub == "capture" || sub == "tga")
	{
		if (args.size() > 1)
		{
			float extent = 0.f;
			if (!fromString(args[1], extent) || extent < MinimapMinExtent)
			{
				nlinfo("DYNMINI: usage: dyn_minimap %s [<extent m>]", sub.c_str());
				return true;
			}
			capture.setExtent(extent);
		}

		extern bool IsInDynWorldSession;
		if (!IsInDynWorldSession)
		{
			nlinfo("DYNMINI: no dyn landscape (not in a dyn world session)");
			return true;
		}

		if (sub == "tga")
		{
			capture.requestCaptureToFile(MinimapCaptureFile);
			nlinfo("DYNMINI: capture + TGA requested (%.0f m, %u px max)",
				capture.getExtent(), capture.getSize());
		}
		else
		{
			capture.requestCapture();
			nlinfo("DYNMINI: capture requested (%.0f m, %u px max)",
				capture.getExtent(), capture.getSize());
		}
		return true;
	}

	if (sub == "state")
	{
		const CVector &center = capture.getLastCenter();
		nlinfo("DYNMINI: state: size=%u px extent=%.0f m pending=%d captures=%u lastImage=%u px lastMeshes=%u lastMs=%.2f lastCenter=(%.1f, %.1f, %.1f) texture=%p",
			capture.getSize(), capture.getExtent(), (int)capture.isCapturePending(),
			capture.getCaptureCount(), capture.getLastImageSize(), capture.getLastMeshCount(),
			capture.getLastCaptureMs(), center.x, center.y, center.z, capture.getTexture());
		return true;
	}

	nlinfo("DYNMINI: usage: dyn_minimap [state | capture [<extent>] | tga [<extent>] | size <px> | extent <m>]");
	return true;
}
