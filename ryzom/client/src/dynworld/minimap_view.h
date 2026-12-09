// DynWorld - in-game map, view side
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

#ifndef DYN_MINIMAP_VIEW_H
#define DYN_MINIMAP_VIEW_H

#include "nel/gui/interface_group.h"

#include "nel/3d/u_material.h"

#include "nel/misc/rgba.h"
#include "nel/misc/types_nl.h"
#include "nel/misc/ucstring.h"

#include <string>
#include <utility>
#include <vector>

namespace NL3D
{
	class UMaterial;
	class UTextureFile;
	class UTextureMem;
}

namespace NLGUI
{
	class CViewRenderer;
	class CCtrlButton;
}

// ***************************************************************************
/**
 * World-space minimap viewport over the tile store of CDynMinimapCapture
 * (docs/DynMinimap.md).
 *
 * A rectangular, north-up window over the explored world: every stored tile
 * is drawn at its world position, so the view is a viewport on an
 * accumulating map, never a re-centered snapshot. The view follows the
 * player until it is panned; the mouse wheel zooms. Both draw and input are
 * gated on IsInDynWorldSession, so the group is inert in legacy sessions.
 *
 * Design note: a CInterfaceGroup child, not a CGroupMap child. CGroupMap
 * draws a single continent-sheet texture (no per-tile hook, its pan/zoom
 * state is private) and plain CViewBase views receive no mouse/wheel events
 * in normal play, while interface groups do.
 */
class CGroupDynMinimap : public CInterfaceGroup
{
public:
	CGroupDynMinimap(const TCtorParam &param);
	~CGroupDynMinimap();

	virtual bool parse(xmlNodePtr cur, CInterfaceGroup *parentGroup) NL_OVERRIDE;
	virtual void draw() NL_OVERRIDE;
	virtual void setActive(bool state) NL_OVERRIDE;
	virtual void checkCoords() NL_OVERRIDE;
	virtual bool handleEvent(const NLGUI::CEventDescriptor &event) NL_OVERRIDE;

	/// Pannable map: the pointer shows the stock pan cursors while over the
	/// view (see CViewPointerRyzom::drawPan).
	virtual bool isPanningMap(bool &panning) const NL_OVERRIDE
	{
		panning = _Panning;
		return true;
	}

	/// Zoom one step around the view center: \a factor > 1 zooms in. The
	/// view width is clamped to the configured min/max.
	void zoomStep(float factor);
	/// Follow the player again (same semantics as CGroupMap::centerOnPlayer).
	void centerOnPlayer();

	/// World position under \a x/\a y (screen coords), using the current view
	/// center and zoom.
	void screenToWorld(sint32 x, sint32 y, double &worldX, double &worldY) const;

	// Landmark support (see docs/DynMinimap.md § User landmarks). The view
	// owns the marker buttons; the store is CDynMinimapLandmarks.
	void setRightClickWorldPos(double x, double y);
	void getRightClickWorldPos(double &x, double &y) const;
	void setSelectedLandmark(sint32 index) { _SelectedLandmark = index; }
	sint32 getSelectedLandmark() const { return _SelectedLandmark; }
	void addLandmark(double worldX, double worldY, const ucstring &title, uint8 type);
	void updateLandmark(sint32 index, const ucstring &title, uint8 type);
	void removeLandmark(sint32 index);
	/// Stop following the player and center the view on landmark \a index.
	void focusLandmark(sint32 index);
	/// Open the stock `enter_landmark_name` dialog for a new landmark at the
	/// last right click (or at the player when \a atPlayerPos).
	void openCreateLandmarkDialog(bool atPlayerPos);
	/// Open it for the selected landmark (rename).
	void openRenameLandmarkDialog();

	/// Width in pixels of the black falloff drawn where the explored tiles
	/// end (0 disables). Clamped to [0, 128].
	void setBorderFade(float pixels);
	float getBorderFade() const { return _BorderFadePx; }

	REFLECT_EXPORT_START(CGroupDynMinimap, CInterfaceGroup)
	REFLECT_EXPORT_END

private:
	/// Center of the view: the player while following, the pan center else.
	void getCenter(double &centerX, double &centerY) const;
	/// Keep the pan center inside the explored-tile bounding box, grown by
	/// the clamp margin (no-op when nothing is explored or margin is 0).
	void clampPanCenter();
	/// Clamp a screen-space quad to the group rect; false when it is fully
	/// outside (drawFilledQuad and the entity dots are not clipped by the
	/// driver).
	static bool clipQuadToGroup(const CGroupDynMinimap &group, float &x, float &y, float &w, float &h);
	/// Inclusive tile-index range covering the viewport at \a viewMeters.
	static void visibleTileRange(double centerX, double centerY, float viewMeters,
		sint32 &txMin, sint32 &txMax, sint32 &tyMin, sint32 &tyMax);

	void drawBackground(NLGUI::CViewRenderer &vr);
	void drawTiles(NLGUI::CViewRenderer &vr, double centerX, double centerY, float pxPerMeter);
	/// Soften the explored border: one black alpha ramp per stored-tile edge
	/// whose neighbour is not stored (docs/DynMinimap.md § Map view).
	void drawBorderFade(NLGUI::CViewRenderer &vr, double centerX, double centerY, float pxPerMeter);
	/// Create the white 1x1 texture and the black-blend material used by
	/// drawBorderFade; false when the driver cannot provide them.
	bool ensureBorderFadeResources();
	void drawPlayerMarker(NLGUI::CViewRenderer &vr, double centerX, double centerY, float pxPerMeter);
	void drawEntityDots(NLGUI::CViewRenderer &vr, double centerX, double centerY, float pxPerMeter);
	/// Load the stock player-position icon (same texture file and driver setup
	/// as CGroupMap::loadPlayerPos); lazily on first draw, once-only on failure.
	void loadPlayerPos();

	/// (Re)create one button per stored landmark, and place the existing ones
	/// at their current world position (pan/zoom/window resize).
	void rebuildLandmarkButtons();
	void updateLandmarkButtons();
	void removeLandmarkButtons();

	// XML settings.
	float _ViewMeters;		// view width in meters (zoom is this value)
	float _MinViewMeters;
	float _MaxViewMeters;
	bool _FollowByDefault;
	bool _Browsable;
	NLMISC::CRGBA _BgColor;
	NLMISC::CRGBA _PlayerColor;
	float _ClampMarginMeters;
	float _BorderFadePx;	// explored-border falloff width, 0 = hard edge
	std::string _PlayerPosTexName;	// heading-rotated player icon (stock map icon)

	// Runtime state.
	NL3D::UMaterial _Material;	// blank until parse created it (no Driver yet)
	// Explored-border fade: unlit blend material over a 1x1 white texture, so
	// only the per-vertex alpha of the black quads varies.
	NL3D::UMaterial _BorderFadeMaterial;
	NL3D::UTextureMem *_BorderFadeTex;
	bool _BorderFadeFailure;
	// Stock player-position icon (player_pos.tga), driver-drawn like CGroupMap.
	NL3D::UMaterial _PlayerPosMaterial;
	NL3D::UTextureFile *_PlayerPosTF;
	uint _PlayerPosTexW;
	uint _PlayerPosTexH;
	bool _PlayerPosLoadFailure;
	bool _FollowPlayer;			// center on the player until the first pan
	bool _Panning;
	sint32 _StartXForPanning;
	sint32 _StartYForPanning;
	double _StartCenterX;		// world center when the pan started
	double _StartCenterY;
	double _PanCenterX;			// view center while not following
	double _PanCenterY;
	/// Disk loads done in the current draw (throttle: the LRU budget may be
	/// smaller than the visible tile count, and a synchronous PNG decode per
	/// missing tile per frame would stall the frame).
	uint _LoadsThisFrame;
	/// Explored-tile keys, refreshed each draw; used for the pan clamp.
	std::vector<std::pair<sint32, sint32> > _StoredTiles;
	/// Dynamic landmark marker buttons (children of this group) and the store
	/// revision they were built from. The store bumps its revision on every
	/// edit, so the view only rebuilds when the content changed.
	std::vector<CCtrlButton*> _LandmarkButtons;
	uint _LandmarkRevision;
	sint32 _SelectedLandmark;	// index of the landmark whose menu is open
	double _RightClickWorldX;	// world position of the last right click
	double _RightClickWorldY;
};

/// Live tuning of the explored-border fade on the map-window view. A negative
/// \a pixels only reads the current value. Returns the applied width in
/// pixels, or -1 when the map-window view is not in the widget tree.
sint32 dynMinimapBorderFade(sint32 pixels);

#endif // DYN_MINIMAP_VIEW_H
