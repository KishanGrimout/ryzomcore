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

#ifndef DYN_MINIMAP_CAPTURE_H
#define DYN_MINIMAP_CAPTURE_H

#include "nel/misc/smart_ptr.h"
#include "nel/misc/types_nl.h"
#include "nel/misc/vector.h"

#include <string>

namespace NL3D
{
	class IDriver;
	class ITexture;
}

class CDynLandscape;

// ***************************************************************************
/**
 * Orthographic top-down capture of the dyn terrain meshes into an offscreen
 * render-target texture.
 *
 * The imagery is produced by rendering the very meshes the world renders
 * (docs/DYNWORLD_MINIMAP_PLAN.md): CDynLandscape::renderTopDown() reuses the
 * landscape's material, textures and shader path, so tiles, relief and
 * player-made voxel edits show up without any extra data pipeline.
 *
 * This class owns the render target, the request state, the timing readouts
 * and the TGA dump; CDynLandscape owns the pass itself because it owns the
 * shader/UBO/material plumbing the pass must reuse.
 *
 * The capture runs on the render thread with a driver and a landscape at
 * hand, so it is pumped from the end of CDynLandscape::render(). Nothing
 * happens while no capture is pending: there is no per-frame cost otherwise.
 */
class CDynMinimapCapture
{
public:
	CDynMinimapCapture();

	/// Ask for a capture on the next landscape render. Requests coalesce:
	/// several calls before the pass produce a single capture.
	void requestCapture();
	/// requestCapture(), plus a read-back of the image to \a fileName
	/// (relative to the client's current directory, overwritten).
	void requestCaptureToFile(const std::string& fileName);

	/// True while a capture is waiting for the render pass.
	bool isCapturePending() const { return _Pending; }

	/// Side of the captured image, in pixels (default: 1024). The effective
	/// size is clamped to the window: the read-back goes through
	/// IDriver::getBufferPart(), which clips to the window rectangle.
	void setSize(uint size);
	uint getSize() const { return _Size; }

	/// Side of the captured world square, in meters, centered on the
	/// landscape refine center (default: 512 m, i.e. 2 px/m at 1024 px).
	void setExtent(float extent);
	float getExtent() const { return _Extent; }

	/// Render target holding the last capture (null until the first capture).
	/// It is a driver render target, not a CViewRenderer file texture: only a
	/// view that draws it through the driver may sample it.
	NL3D::ITexture* getTexture() const { return _Texture; }

	/// Debug readouts.
	uint getCaptureCount() const { return _CaptureCount; }
	/// CPU time (milliseconds) spent in the last capture pass, read-back
	/// included. GPU time is not measured (no GPU timer in P0).
	double getLastCaptureMs() const { return _LastCaptureMs; }
	/// Region meshes drawn by the last capture.
	uint getLastMeshCount() const { return _LastMeshCount; }
	/// Effective image size of the last capture (after the window clamp).
	uint getLastImageSize() const { return _LastImageSize; }
	/// World center of the last capture.
	const NLMISC::CVector& getLastCenter() const { return _LastCenter; }

	/// Run the pending capture, if any. Must be called on the render thread,
	/// with the landscape's vertex buffers unlocked. The driver state the
	/// pass changes is saved and restored around it.
	void pump(NL3D::IDriver& driver, CDynLandscape& landscape, const NLMISC::CVector& center);

private:
	/// (Re)allocate the render target when \a size changed.
	void ensureRenderTarget(NL3D::IDriver& driver, uint size);
	/// Read the bound render target back into \a fileName (TGA, upright).
	void dumpToFile(NL3D::IDriver& driver, uint size, const std::string& fileName);

	NLMISC::CSmartPtr<NL3D::ITexture> _Texture;
	uint _Size;
	float _Extent;
	bool _Pending;
	/// File to dump after the pending capture; empty = no dump.
	std::string _DumpFileName;

	uint _AllocatedSize;
	uint _CaptureCount;
	double _LastCaptureMs;
	uint _LastMeshCount;
	uint _LastImageSize;
	NLMISC::CVector _LastCenter;
};

// ***************************************************************************
/// The client's single minimap capture state. Deliberately never destroyed:
/// it holds a driver-owned texture and would otherwise have to outlive the
/// driver's own static teardown ordering.
CDynMinimapCapture& dynMinimapCapture();

#endif // DYN_MINIMAP_CAPTURE_H
