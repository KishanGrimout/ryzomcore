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

#include "stdpch.h"

#include "dynworld/minimap_view.h"

#include "dynworld/minimap_capture.h"

#include "nel/3d/material.h"

#include "../interface_v3/interface_manager.h"
#include "nel/gui/action_handler.h"
#include "nel/gui/db_manager.h"
#include "nel/gui/view_renderer.h"
#include "nel/gui/widget_manager.h"
#include "nel/3d/u_texture.h"
#include "nel/misc/bitmap.h"
#include "nel/misc/cdb_leaf.h"
#include "nel/misc/file.h"
#include "nel/misc/geom_ext.h"
#include "nel/misc/path.h"
#include "nel/misc/factory.h"
#include "nel/misc/xml_auto_ptr.h"

#include "../entities.h"
#include "../global.h"

#include <algorithm>
#include <cfloat>
#include <cstring>

using namespace NLMISC;
using namespace NL3D;
using namespace std;

// Lower bound of the resident budget while a map view is displayed, and the
// capture default it falls back to when the view hides or dies (see
// CDynMinimapCapture::setResidentBudget). The view raises the budget above
// this to cover every tile cell it can display: a fixed budget smaller than
// the visible tile count made the LRU evict on-screen tiles every frame.
static const uint ActiveResidentBudget = 64;
static const uint DefaultResidentBudget = 16;
// Extra resident slots above the visible cell count, so a capture that lands
// on a tile while the view is drawn never has to evict a tile the view shows.
static const uint ResidentBudgetHeadroom = 16;

// Synchronous PNG decodes the view may pay per frame when it browses past the
// resident budget; the remaining visible tiles draw once they are loaded.
static const uint MaxTileLoadsPerFrame = 2;

// Marker/dot sizes, in screen pixels.
static const float PlayerMarkerOuter = 5.f;
static const float PlayerMarkerInner = 3.f;
static const float EntityDotSize = 3.f;

// Session gating node: 1 while the client is in a dynworld session. Written
// by this view and read by pure-XML links in map.xml, so the stock map window
// can switch between the blank stock map and the dyn view without a shared
// C++ edit. The node name must match the <variable> in map.xml.
static const char *const InSessionDbPath = "LOCAL:DYNWORLD:IN_SESSION";

extern bool IsInDynWorldSession;

/// Publish the session flag to the DB node (write-on-change). Must run even
/// when the view is not drawn (legacy session early return), so the links see
/// transitions in both directions.
static void syncInSessionDbNode()
{
	NLMISC::CCDBNodeLeaf *node = NLGUI::CDBManager::getInstance()->getDbProp(InSessionDbPath, true);
	if (node == nullptr)
		return;
	const sint64 value = IsInDynWorldSession ? 1 : 0;
	if (node->getValue64() != value)
		node->setValue64(value);
}

NLMISC_REGISTER_OBJECT(CViewBase, CGroupDynMinimap, std::string, "dynminimap");

// ***************************************************************************

CGroupDynMinimap::CGroupDynMinimap(const TCtorParam &param)
: CInterfaceGroup(param)
, _ViewMeters(768.f)
, _MinViewMeters(256.f)
, _MaxViewMeters(4096.f)
, _FollowByDefault(true)
, _Browsable(true)
, _BgColor(CRGBA(20, 24, 28, 200))
, _PlayerColor(CRGBA(255, 255, 255, 255))
, _ClampMarginMeters(0.f)
, _PlayerPosTexName("player_pos.tga")
, _PlayerPosTF(nullptr)
, _PlayerPosTexW(0)
, _PlayerPosTexH(0)
, _PlayerPosLoadFailure(false)
, _FollowPlayer(true)
, _Panning(false)
, _StartXForPanning(0)
, _StartYForPanning(0)
, _StartCenterX(0.0)
, _StartCenterY(0.0)
, _PanCenterX(0.0)
, _PanCenterY(0.0)
, _LoadsThisFrame(0)
{
}

// ***************************************************************************

CGroupDynMinimap::~CGroupDynMinimap()
{
	// Give the raised resident budget back; a still-visible sibling view
	// raises it again on its next draw.
	dynMinimapCapture().setResidentBudget(DefaultResidentBudget);
	if (Driver)
	{
		if (!_PlayerPosMaterial.empty())
			Driver->deleteMaterial(_PlayerPosMaterial);
		if (_PlayerPosTF)
			Driver->deleteTextureFile(_PlayerPosTF);
	}
	_PlayerPosTF = nullptr;
}

// ***************************************************************************

bool CGroupDynMinimap::parse(xmlNodePtr cur, CInterfaceGroup *parentGroup)
{
	if (!CInterfaceGroup::parse(cur, parentGroup))
		return false;

	CXMLAutoPtr prop((const char*) xmlGetProp(cur, (xmlChar*)"view_meters"));
	if (prop) fromString((const char*)prop, _ViewMeters);
	prop = (char*) xmlGetProp(cur, (xmlChar*)"min_view_meters");
	if (prop) fromString((const char*)prop, _MinViewMeters);
	prop = (char*) xmlGetProp(cur, (xmlChar*)"max_view_meters");
	if (prop) fromString((const char*)prop, _MaxViewMeters);
	prop = (char*) xmlGetProp(cur, (xmlChar*)"clamp_margin");
	if (prop) fromString((const char*)prop, _ClampMarginMeters);
	prop = (char*) xmlGetProp(cur, (xmlChar*)"follow");
	if (prop) _FollowByDefault = strcmp((const char*)prop, "false") != 0 && strcmp((const char*)prop, "0") != 0;
	prop = (char*) xmlGetProp(cur, (xmlChar*)"browsable");
	if (prop) _Browsable = strcmp((const char*)prop, "false") != 0 && strcmp((const char*)prop, "0") != 0;
	prop = (char*) xmlGetProp(cur, (xmlChar*)"bg_color");
	if (prop) _BgColor = convertColor(prop);
	prop = (char*) xmlGetProp(cur, (xmlChar*)"player_color");
	if (prop) _PlayerColor = convertColor(prop);
	// Same icon the stock map window uses (CGroupMap player_pos_tex).
	prop = (char*) xmlGetProp(cur, (xmlChar*)"player_pos_tex");
	if (prop) _PlayerPosTexName = (const char*)prop;

	_ViewMeters = std::min(std::max(_ViewMeters, _MinViewMeters), _MaxViewMeters);
	_FollowPlayer = _FollowByDefault;
	_PanCenterX = _PanCenterY = 0.0;

	if (Driver != nullptr && _Material.empty())
	{
		_Material = Driver->createMaterial();
		if (!_Material.empty())
		{
			_Material.initUnlit();
			_Material.setSrcBlend(UMaterial::srcalpha);
			_Material.setDstBlend(UMaterial::invsrcalpha);
			_Material.setBlend(true);
			_Material.setZFunc(UMaterial::always);
			_Material.setZWrite(false);
			// One modulate stage: tile color x diffuse (the draw color).
			_Material.texEnvOpRGB(0, UMaterial::Modulate);
			_Material.texEnvArg0RGB(0, UMaterial::Texture, UMaterial::SrcColor);
			_Material.texEnvArg1RGB(0, UMaterial::Diffuse, UMaterial::SrcColor);
			_Material.texEnvOpAlpha(0, UMaterial::Modulate);
			_Material.texEnvArg0Alpha(0, UMaterial::Texture, UMaterial::SrcAlpha);
			_Material.texEnvArg1Alpha(0, UMaterial::Diffuse, UMaterial::SrcAlpha);
		}
	}

	return true;
}

// ***************************************************************************

void CGroupDynMinimap::setActive(bool state)
{
	// Also a sync point: the window can be (re)activated without a draw()
	// (closed window), and the links need the current session flag.
	syncInSessionDbNode();
	CInterfaceGroup::setActive(state);
	if (!state)
		dynMinimapCapture().setResidentBudget(DefaultResidentBudget);
}

// ***************************************************************************

void CGroupDynMinimap::zoomStep(float factor)
{
	if (factor <= 0.f)
		return;
	// The view center is the anchor (the player while following, the pan
	// center otherwise), matching CGroupMap's center-anchored zoom.
	const float newViewMeters = std::min(std::max(_ViewMeters / factor, _MinViewMeters), _MaxViewMeters);
	if (newViewMeters != _ViewMeters)
		_ViewMeters = newViewMeters;
}

// ***************************************************************************

void CGroupDynMinimap::centerOnPlayer()
{
	_FollowPlayer = true;
}

// ***************************************************************************

void CGroupDynMinimap::getCenter(double &centerX, double &centerY) const
{
	if (_FollowPlayer)
	{
		CEntityCL *user = EntitiesMngr.entity(0);
		if (user != nullptr)
		{
			centerX = user->pos().x;
			centerY = user->pos().y;
			return;
		}
	}
	centerX = _PanCenterX;
	centerY = _PanCenterY;
}

// ***************************************************************************

void CGroupDynMinimap::clampPanCenter()
{
	if (_ClampMarginMeters <= 0.f || _StoredTiles.empty())
		return;

	const double tileMeters = CDynMinimapCapture::TileMeters;
	double minX = DBL_MAX, minY = DBL_MAX, maxX = -DBL_MAX, maxY = -DBL_MAX;
	for (uint i = 0; i < _StoredTiles.size(); ++i)
	{
		minX = std::min(minX, (double)_StoredTiles[i].first * tileMeters);
		minY = std::min(minY, (double)_StoredTiles[i].second * tileMeters);
		maxX = std::max(maxX, ((double)_StoredTiles[i].first + 1.0) * tileMeters);
		maxY = std::max(maxY, ((double)_StoredTiles[i].second + 1.0) * tileMeters);
	}
	const double margin = _ClampMarginMeters;
	_PanCenterX = std::min(std::max(_PanCenterX, minX - margin), maxX + margin);
	_PanCenterY = std::min(std::max(_PanCenterY, minY - margin), maxY + margin);
}

// ***************************************************************************

bool CGroupDynMinimap::clipQuadToGroup(const CGroupDynMinimap &group, float &x, float &y, float &w, float &h)
{
	const float gx1 = (float)group._XReal + group._WReal;
	const float gy1 = (float)group._YReal + group._HReal;
	float x1 = x + w;
	float y1 = y + h;
	x = std::max(x, (float)group._XReal);
	y = std::max(y, (float)group._YReal);
	x1 = std::min(x1, gx1);
	y1 = std::min(y1, gy1);
	if (x1 <= x || y1 <= y)
		return false;
	w = x1 - x;
	h = y1 - y;
	return true;
}

// ***************************************************************************

void CGroupDynMinimap::drawBackground(CViewRenderer &vr)
{
	// drawFilledQuad is not clipped by the driver: fill exactly the view rect.
	CRGBA gcol = CWidgetManager::getInstance()->getGlobalColorForContent();
	CRGBA col = _BgColor;
	col.A = (uint8)(((sint32)col.A * ((sint32)gcol.A + 1)) >> 8);
	vr.drawFilledQuad(_XReal, _YReal, _WReal, _HReal, col);
}

// ***************************************************************************

void CGroupDynMinimap::visibleTileRange(double centerX, double centerY, float viewMeters,
	sint32 &txMin, sint32 &txMax, sint32 &tyMin, sint32 &tyMax)
{
	const double tileMeters = CDynMinimapCapture::TileMeters;
	const double halfView = viewMeters * 0.5;
	txMin = (sint32)std::floor((centerX - halfView) / tileMeters);
	txMax = (sint32)std::floor((centerX + halfView) / tileMeters);
	tyMin = (sint32)std::floor((centerY - halfView) / tileMeters);
	tyMax = (sint32)std::floor((centerY + halfView) / tileMeters);
}

// ***************************************************************************

void CGroupDynMinimap::drawTiles(CViewRenderer &vr, double centerX, double centerY, float pxPerMeter)
{
	if (_Material.empty())
		return;

	CDynMinimapCapture &capture = dynMinimapCapture();
	const double tileMeters = CDynMinimapCapture::TileMeters;
	sint32 txMin, txMax, tyMin, tyMax;
	visibleTileRange(centerX, centerY, _ViewMeters, txMin, txMax, tyMin, tyMax);

	CRGBA gcol = CWidgetManager::getInstance()->getGlobalColorForContent();
	CRGBA col(255, 255, 255, (uint8)(((sint32)255 * ((sint32)gcol.A + 1)) >> 8));

	for (sint32 ty = tyMin; ty <= tyMax; ++ty)
	{
		for (sint32 tx = txMin; tx <= txMax; ++tx)
		{
			if (!capture.isTileStored(tx, ty))
				continue;

			ITexture *tex = capture.getTileTexture(tx, ty);
			if (tex != nullptr)
			{
				// Touching every drawn tile keeps the LRU reaper (which runs
				// after each capture) away from the tiles on screen.
				capture.touchTile(tx, ty);
			}
			else
			{
				// Throttle the synchronous disk loads: with a visible range
				// wider than the resident budget, loading every missing tile
				// every frame would stall the frame and thrash the LRU.
				if (_LoadsThisFrame >= MaxTileLoadsPerFrame)
					continue;
				++_LoadsThisFrame;
				tex = capture.ensureTileLoaded(tx, ty);
				if (tex == nullptr)
					continue;
			}

			// Screen rect of the tile (world +Y is screen up; UI origin is
			// bottom-left). Rounding keeps adjacent tiles seam-free.
			const float sx0f = (float)(_XReal + ((double)tx * tileMeters - centerX) * pxPerMeter + _WReal * 0.5);
			const float sy0f = (float)(_YReal + ((double)ty * tileMeters - centerY) * pxPerMeter + _HReal * 0.5);
			const float sx1f = (float)(_XReal + ((double)(tx + 1) * tileMeters - centerX) * pxPerMeter + _WReal * 0.5);
			const float sy1f = (float)(_YReal + ((double)(ty + 1) * tileMeters - centerY) * pxPerMeter + _HReal * 0.5);
			const sint32 sx0 = (sint32)sx0f;
			const sint32 sy0 = (sint32)sy0f;
			const sint32 sw = (sint32)sx1f - sx0;
			const sint32 sh = (sint32)sy1f - sy0;
			if (sw <= 0 || sh <= 0)
				continue;
			// drawCustom clips the quad to the current clip window (the group
			// rect set by makeNewClip), so only the fully-outside case is ours.
			if (sx0 > _XReal + _WReal || sx0 + sw < _XReal || sy0 > _YReal + _HReal || sy0 + sh < _YReal)
				continue;

			// Orientation: render targets are GL bottom-up (south at V=0),
			// store images are upright (north at V=0). drawCustom puts
			// uv0Min.V at the top of the quad and uv0Max.V at the bottom.
			CUV uvMin, uvMax;
			if (capture.isTileRenderTarget(tx, ty))
			{
				uvMin = CUV(0.f, 1.f);
				uvMax = CUV(1.f, 0.f);
			}
			else
			{
				uvMin = CUV(0.f, 0.f);
				uvMax = CUV(1.f, 1.f);
			}

			_Material.getObjectPtr()->setTexture(0, tex);
			vr.drawCustom(sx0, sy0, sw, sh, uvMin, uvMax, col, _Material);
		}
	}
}

// ***************************************************************************

void CGroupDynMinimap::loadPlayerPos()
{
	if (_PlayerPosLoadFailure)
		return;
	_PlayerPosLoadFailure = true;
	if (Driver == nullptr)
		return;
	if (_PlayerPosMaterial.empty())
	{
		_PlayerPosMaterial = Driver->createMaterial();
		if (_PlayerPosMaterial.empty())
			return;
		// Same driver setup as the stock CGroupMap player icon.
		_PlayerPosMaterial.initUnlit();
		_PlayerPosMaterial.setSrcBlend(UMaterial::srcalpha);
		_PlayerPosMaterial.setDstBlend(UMaterial::invsrcalpha);
		_PlayerPosMaterial.setBlend(true);
		_PlayerPosMaterial.setZFunc(UMaterial::always);
		_PlayerPosMaterial.setZWrite(false);
	}
	std::string fullName = NLMISC::CPath::lookup(_PlayerPosTexName, false, false);
	if (fullName.empty())
	{
		nlwarning("DYNMINI: cannot find player pos texture '%s'", _PlayerPosTexName.c_str());
		return;
	}
	uint32 w, h;
	NLMISC::CIFile bm;
	if (bm.open(fullName))
	{
		try
		{
			NLMISC::CBitmap::loadSize(fullName, w, h);
		}
		catch (const NLMISC::Exception &e)
		{
			nlwarning("DYNMINI: %s", e.what());
			return;
		}
	}
	else
	{
		nlwarning("DYNMINI: cannot open player pos texture '%s'", fullName.c_str());
		return;
	}
	_PlayerPosTF = Driver->createTextureFile(fullName);
	if (!_PlayerPosTF)
		return;
	_PlayerPosTF->setWrapS(NL3D::UTexture::Clamp);
	_PlayerPosTF->setWrapT(NL3D::UTexture::Clamp);
	_PlayerPosTexW = w;
	_PlayerPosTexH = h;
	_PlayerPosMaterial.setTexture(_PlayerPosTF);
	_PlayerPosLoadFailure = false;
}

// ***************************************************************************

void CGroupDynMinimap::drawPlayerMarker(CViewRenderer &vr, double centerX, double centerY, float pxPerMeter)
{
	CEntityCL *user = EntitiesMngr.entity(0);
	if (user == nullptr)
		return;

	const CVectorD &pos = user->pos();
	const float sx = (float)(_XReal + (pos.x - centerX) * pxPerMeter + _WReal * 0.5);
	const float sy = (float)(_YReal + (pos.y - centerY) * pxPerMeter + _HReal * 0.5);

	CRGBA gcol = CWidgetManager::getInstance()->getGlobalColorForContent();

	if (!_PlayerPosTF && !_PlayerPosLoadFailure)
		loadPlayerPos();

	if (_PlayerPosTF != nullptr && _PlayerPosTexW != 0 && _PlayerPosTexH != 0)
	{
		// Same heading-rotated icon as the stock map window (CGroupMap::draw):
		// flush the view-renderer batch, then draw the icon immediately through
		// the driver with the current clip window as scissor.
		vr.flush();
		NL3D::CScissor oldScissor = Driver->getScissor();
		sint32 clipX, clipY, clipW, clipH;
		vr.getClipWindow(clipX, clipY, clipW, clipH);
		uint32 sw, sh;
		vr.getScreenSize(sw, sh);
		NL3D::CScissor newScissor;
		newScissor.X = clipX / (float)sw;
		newScissor.Y = clipY / (float)sh;
		newScissor.Width = clipW / (float)sw;
		newScissor.Height = clipH / (float)sh;
		Driver->setScissor(newScissor);

		// Rotated bitmap: the icon tip points along the player heading.
		const NLMISC::CVector &front3f = user->front();
		NLMISC::CVector2f front(front3f.x, front3f.y);
		NLMISC::CVector2f right(front3f.y, -front3f.x);
		NLMISC::CVector center(sx, sy, 0.f);
		NLMISC::CQuadColorUV quv;
		quv.V0 = center - 0.5f * (float)_PlayerPosTexW * right - 0.5f * (float)_PlayerPosTexH * front;
		quv.V1 = center + 0.5f * (float)_PlayerPosTexW * right - 0.5f * (float)_PlayerPosTexH * front;
		quv.V2 = center + 0.5f * (float)_PlayerPosTexW * right + 0.5f * (float)_PlayerPosTexH * front;
		quv.V3 = center - 0.5f * (float)_PlayerPosTexW * right + 0.5f * (float)_PlayerPosTexH * front;
		quv.Uv0.set(0.f, 1.f);
		quv.Uv1.set(1.f, 1.f);
		quv.Uv2.set(1.f, 0.f);
		quv.Uv3.set(0.f, 0.f);
		CRGBA col(255, 255, 255, gcol.A);
		quv.Color0 = quv.Color1 = quv.Color2 = quv.Color3 = col;
		quv.V0.x /= (float)sw;
		quv.V0.y /= (float)sh;
		quv.V1.x /= (float)sw;
		quv.V1.y /= (float)sh;
		quv.V2.x /= (float)sw;
		quv.V2.y /= (float)sh;
		quv.V3.x /= (float)sw;
		quv.V3.y /= (float)sh;
		Driver->drawQuads(&quv, 1, _PlayerPosMaterial);

		Driver->setScissor(oldScissor);
		return;
	}

	// Fallback (icon missing or failed to load): flat marker circles.
	CRGBA outer = _PlayerColor;
	outer.A = (uint8)(((sint32)outer.A * ((sint32)gcol.A + 1)) >> 8);
	CRGBA inner = CRGBA(0, 0, 0, outer.A);

	// Dark core over the player color: visible on any terrain. Both quads are
	// clamped to the group rect (drawFilledQuad does not clip).
	float x = sx - PlayerMarkerOuter;
	float y = sy - PlayerMarkerOuter;
	float w = PlayerMarkerOuter * 2.f;
	float h = PlayerMarkerOuter * 2.f;
	if (clipQuadToGroup(*this, x, y, w, h))
		vr.drawFilledQuad((sint32)x, (sint32)y, (sint32)w, (sint32)h, outer);
	x = sx - PlayerMarkerInner;
	y = sy - PlayerMarkerInner;
	w = PlayerMarkerInner * 2.f;
	h = PlayerMarkerInner * 2.f;
	if (clipQuadToGroup(*this, x, y, w, h))
		vr.drawFilledQuad((sint32)x, (sint32)y, (sint32)w, (sint32)h, inner);
}

// ***************************************************************************

void CGroupDynMinimap::drawEntityDots(CViewRenderer &vr, double centerX, double centerY, float pxPerMeter)
{
	CRGBA gcol = CWidgetManager::getInstance()->getGlobalColorForContent();

	for (sint32 i = 1; i < 256; ++i)
	{
		CEntityCL *entity = EntitiesMngr.entity(i);
		if (entity == nullptr || !entity->getDisplayInRadar())
			continue;

		const CVectorD &pos = entity->pos();
		const float sx = (float)(_XReal + (pos.x - centerX) * pxPerMeter + _WReal * 0.5);
		const float sy = (float)(_YReal + (pos.y - centerY) * pxPerMeter + _HReal * 0.5);

		CRGBA col = entity->getColor();
		col.A = (uint8)(((sint32)col.A * ((sint32)gcol.A + 1)) >> 8);

		float x = sx - EntityDotSize * 0.5f;
		float y = sy - EntityDotSize * 0.5f;
		float w = EntityDotSize;
		float h = EntityDotSize;
		if (clipQuadToGroup(*this, x, y, w, h))
			vr.drawFilledQuad((sint32)x, (sint32)y, (sint32)w, (sint32)h, col);
	}
}

// ***************************************************************************

void CGroupDynMinimap::draw()
{
	// Publish the session flag before the early return: the XML links use it
	// to switch the stock map and the dyn view, and the flag must change even
	// when this view draws nothing (legacy session).
	syncInSessionDbNode();
	// Hidden in legacy sessions: no dyn tile store exists there. Checked
	// before anything else, including the clip setup.
	if (!IsInDynWorldSession)
		return;
	if (!_Active)
		return;

	CViewRenderer &vr = *CViewRenderer::getInstance();
	if (vr.isMinimized())
		return;
	if (_WReal <= 0 || _HReal <= 0 || _ViewMeters <= 0.f)
		return;

	sint32 oldSciX, oldSciY, oldSciW, oldSciH;
	makeNewClip(oldSciX, oldSciY, oldSciW, oldSciH);

	_LoadsThisFrame = 0;
	if (!_FollowPlayer)
	{
		dynMinimapCapture().getStoredTiles(_StoredTiles);
		clampPanCenter();
	}

	double centerX, centerY;
	getCenter(centerX, centerY);
	const float pxPerMeter = (float)_WReal / _ViewMeters;

	// Size the resident budget to the viewport while the view is displayed
	// (restored by setActive(false)/the destructor). A fully zoomed-out view
	// spans up to 17x17 tiles: a fixed budget below that count made the LRU
	// evict on-screen tiles every frame, and only two reloaded per frame, so
	// a rotating handful of tiles was always missing. The visible cell count
	// is an upper bound on the stored tiles the view will draw.
	{
		sint32 txMin, txMax, tyMin, tyMax;
		visibleTileRange(centerX, centerY, _ViewMeters, txMin, txMax, tyMin, tyMax);
		const uint visibleCells = (uint)(txMax - txMin + 1) * (uint)(tyMax - tyMin + 1);
		dynMinimapCapture().setResidentBudget(
			std::max<uint>(ActiveResidentBudget, visibleCells + ResidentBudgetHeadroom));
	}

	drawBackground(vr);
	drawTiles(vr, centerX, centerY, pxPerMeter);
	drawPlayerMarker(vr, centerX, centerY, pxPerMeter);
	drawEntityDots(vr, centerX, centerY, pxPerMeter);

	restoreClip(oldSciX, oldSciY, oldSciW, oldSciH);
}

// ***************************************************************************

bool CGroupDynMinimap::handleEvent(const NLGUI::CEventDescriptor &event)
{
	// Inert in legacy sessions.
	if (!IsInDynWorldSession)
		return false;
	if (!_Active)
		return false;
	if (!_Browsable || event.getType() != NLGUI::CEventDescriptor::mouse)
		return CInterfaceGroup::handleEvent(event);

	const NLGUI::CEventDescriptorMouse &eventDesc = (const NLGUI::CEventDescriptorMouse &)event;

	if (eventDesc.getEventTypeExtended() == NLGUI::CEventDescriptorMouse::mouseleftdown)
	{
		if (!isIn(eventDesc.getX(), eventDesc.getY()))
			return CInterfaceGroup::handleEvent(event);
		CWidgetManager::getInstance()->setCapturePointerLeft(this);
		_Panning = true;
		_StartXForPanning = eventDesc.getX();
		_StartYForPanning = eventDesc.getY();
		getCenter(_StartCenterX, _StartCenterY);
		return true;
	}

	if (eventDesc.getEventTypeExtended() == NLGUI::CEventDescriptorMouse::mouseleftup)
	{
		if (CWidgetManager::getInstance()->getCapturePointerLeft() != this)
			return false;
		_Panning = false;
		return true;
	}

	if (eventDesc.getEventTypeExtended() == NLGUI::CEventDescriptorMouse::mousemove)
	{
		if (CWidgetManager::getInstance()->getCapturePointerLeft() != this || !_Panning)
			return CInterfaceGroup::handleEvent(event);
		if (_WReal <= 0 || _ViewMeters <= 0.f)
			return true;
		const float pxPerMeter = (float)_WReal / _ViewMeters;
		// The world point grabbed at the pan start follows the cursor: with
		// world +Y = screen up, a cursor step maps 1:1 to the opposite center
		// step in meters.
		_PanCenterX = _StartCenterX + (double)(_StartXForPanning - eventDesc.getX()) / pxPerMeter;
		_PanCenterY = _StartCenterY + (double)(_StartYForPanning - eventDesc.getY()) / pxPerMeter;
		_FollowPlayer = false;
		return true;
	}

	if (eventDesc.getEventTypeExtended() == NLGUI::CEventDescriptorMouse::mousewheel && !_Panning)
	{
		if (!isIn(eventDesc.getX(), eventDesc.getY()))
			return CInterfaceGroup::handleEvent(event);
		sint32 wheel = eventDesc.getWheel();
		float newViewMeters = _ViewMeters;
		while (wheel != 0)
		{
			if (wheel < 0)
			{
				newViewMeters *= 1.3f;
				if (newViewMeters > _MaxViewMeters)
				{
					newViewMeters = _MaxViewMeters;
					break;
				}
				++wheel;
			}
			else
			{
				newViewMeters *= 0.7f;
				if (newViewMeters < _MinViewMeters)
				{
					newViewMeters = _MinViewMeters;
					break;
				}
				--wheel;
			}
		}
		if (newViewMeters != _ViewMeters && newViewMeters > 0.f)
		{
			if (!_FollowPlayer)
			{
				// Keep the world point under the cursor fixed while zooming.
				const float pxPerMeterOld = (float)_WReal / _ViewMeters;
				const float pxPerMeterNew = (float)_WReal / newViewMeters;
				const double anchorX = eventDesc.getX() - (_XReal + _WReal * 0.5);
				const double anchorY = eventDesc.getY() - (_YReal + _HReal * 0.5);
				const double worldX = _PanCenterX + anchorX / pxPerMeterOld;
				const double worldY = _PanCenterY + anchorY / pxPerMeterOld;
				_PanCenterX = worldX - anchorX / pxPerMeterNew;
				_PanCenterY = worldY - anchorY / pxPerMeterNew;
			}
			_ViewMeters = newViewMeters;
		}
		return true;
	}

	return CInterfaceGroup::handleEvent(event);
}

// ***************************************************************************
// Stock map-window button dispatch.
//
// The header buttons in map.xml call the dynmap_* handlers. In a dynworld
// session they drive CGroupDynMinimap; otherwise they forward to the stock
// CGroupMap handler with the caller's params, so a legacy session behaves
// exactly as before. The dyn view is found by its fixed map-window id; the
// parameters keep targeting the stock map for the fallback path.

static const char *const MapWindowDynMinimapId = "ui:interface:map:content:map_content:dyn_minimap";

static CGroupDynMinimap *getMapWindowDynMinimap()
{
	return dynamic_cast<CGroupDynMinimap *>(CWidgetManager::getInstance()->getElementFromId(MapWindowDynMinimapId));
}

static void forwardToStockMapHandler(const char *handler, CCtrlBase *caller, const std::string &params)
{
	CAHManager::getInstance()->runActionHandler(handler, caller, params);
}

class CAHDynMapSync : public IActionHandler
{
	virtual void execute(CCtrlBase * /* caller */, const std::string & /* params */) NL_OVERRIDE
	{
		syncInSessionDbNode();
	}
};
REGISTER_ACTION_HANDLER(CAHDynMapSync, "dynmap_sync");

class CAHDynMapZoomIn : public IActionHandler
{
	virtual void execute(CCtrlBase *caller, const std::string &params) NL_OVERRIDE
	{
		if (IsInDynWorldSession)
		{
			CGroupDynMinimap *view = getMapWindowDynMinimap();
			if (view != nullptr)
				view->zoomStep(1.3f);
			return;
		}
		forwardToStockMapHandler("map_zoom_in", caller, params);
	}
};
REGISTER_ACTION_HANDLER(CAHDynMapZoomIn, "dynmap_zoom_in");

class CAHDynMapZoomOut : public IActionHandler
{
	virtual void execute(CCtrlBase *caller, const std::string &params) NL_OVERRIDE
	{
		if (IsInDynWorldSession)
		{
			CGroupDynMinimap *view = getMapWindowDynMinimap();
			if (view != nullptr)
				view->zoomStep(1.f / 1.3f);
			return;
		}
		forwardToStockMapHandler("map_zoom_out", caller, params);
	}
};
REGISTER_ACTION_HANDLER(CAHDynMapZoomOut, "dynmap_zoom_out");

class CAHDynMapCenter : public IActionHandler
{
	virtual void execute(CCtrlBase *caller, const std::string &params) NL_OVERRIDE
	{
		if (IsInDynWorldSession)
		{
			CGroupDynMinimap *view = getMapWindowDynMinimap();
			if (view != nullptr)
				view->centerOnPlayer();
			return;
		}
		forwardToStockMapHandler("map_center", caller, params);
	}
};
REGISTER_ACTION_HANDLER(CAHDynMapCenter, "dynmap_center");

// There is no parent map in a dyn session: the button is hidden by map.xml.
class CAHDynMapBack : public IActionHandler
{
	virtual void execute(CCtrlBase *caller, const std::string &params) NL_OVERRIDE
	{
		if (IsInDynWorldSession)
			return;
		forwardToStockMapHandler("map_back", caller, params);
	}
};
REGISTER_ACTION_HANDLER(CAHDynMapBack, "dynmap_back");

// ***************************************************************************
