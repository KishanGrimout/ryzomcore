// DynWorld - based on 'Ryzom - MMORPG Framework <http://dev.ryzom.com/projects/ryzom/>'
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

#include "stdpch.h"

#include "dynworld/dyn_water.h"

#include "nel/3d/scene.h"
#include "nel/3d/scene_user.h"
#include "nel/3d/shape.h"
#include "nel/3d/shape_bank.h"
#include "nel/3d/transform_shape.h"
#include "nel/3d/water_shape.h"
#include "nel/3d/u_scene.h"

#include "nel/misc/debug.h"
#include "nel/misc/command.h"
#include "nel/misc/file.h"
#include "nel/misc/path.h"
#include "nel/misc/polygon.h"

#include "game_share/dynworld/dyn_water_defs.h"

#include "continent_manager.h"
#include "continent.h"
#include "dynworld/dyn_continent.h"

using namespace NLMISC;
using namespace NL3D;

extern CContinentManager ContinentMngr;

namespace
{
	// Dyn-only shape bank name, so the world quad never aliases a stock/IG
	// water shape. The cloned shape stays in the bank for the whole session.
	const char *const DynWaterShapeName = "dyn_ocean_water.shape";

	// Half extent of the world-anchored ocean quad, in metres. The generated
	// world is far smaller, but the plane must reach the horizon; terrain
	// depth-tests over it so only the visible sea is shaded.
	const float OceanHalfExtent = 100000.f;

	// Stock water shapes shipped inside the mounted data BNPs. The first one
	// that loads and is a CWaterShape provides the texturing/settings; its
	// authored pond polygon is replaced by the world quad below. The generic
	// water assets (`WaterEnvmap`, `WaterBump`, `WaterDisplace`, ...) resolve
	// to the `newbieland_maps.bnp` DDS files, so these shapes render with a
	// complete texture set without any extra data path.
	const char *const StockWaterShapeCandidates[] =
	{
		"Water_village_nb_01.shape",
		"Water_bassin-3.shape",
		"ju_water_marais_01.shape",
		"Water_Fyros_Oasis_est.shape",
		"Fy_brandon_lake.shape",
		"water_fyros_oasis01.shape",
		"Water01.shape",
		NULL
	};

	// Load a shape file into a fresh IShape. Mirrors CShapeBank::load but keeps
	// ownership local, so the caller can inspect the instance before deciding.
	IShape *loadShapeFile(const char *shapeName)
	{
		const std::string path = CPath::lookup(shapeName, false);
		if (path.empty())
			return NULL;

		CIFile file;
		if (!file.open(path))
			return NULL;

		CShapeStream shapeStream;
		try
		{
			file.serial(shapeStream);
		}
		catch (const Exception &e)
		{
			nlwarning("CDynWater: cannot load water shape '%s': %s", shapeName, e.what());
			// CShapeStream does not own the pointer on a failed read.
			delete shapeStream.getShapePointer();
			return NULL;
		}
		return shapeStream.getShapePointer();
	}
}

CDynWater::CDynWater()
	: m_scene(NULL)
	, m_instance(NULL)
	, m_renderOffsetZ(0.f)
	, m_visible(true)
	, m_loggedFailure(false)
{
}

CDynWater::~CDynWater()
{
	release();
}

float CDynWater::getLevelZ() const
{
	return DynWater::planeWorldZ() + m_renderOffsetZ;
}

void CDynWater::setRenderOffsetZ(float offsetZ)
{
	m_renderOffsetZ = offsetZ;
	if (m_instance != NULL)
		m_instance->setPos(CVector(0.f, 0.f, getLevelZ()));
}

void CDynWater::setVisible(bool visible)
{
	m_visible = visible;
	if (m_instance == NULL)
		return;

	if (visible)
		m_instance->show();
	else
		m_instance->hide();
}

bool CDynWater::init(UScene *scene)
{
	if (m_instance != NULL)
		return true;

	if (scene == NULL)
	{
		nlwarning("CDynWater: cannot create the water surface without a scene");
		return false;
	}

	CSceneUser *sceneUser = dynamic_cast<CSceneUser *>(scene);
	if (sceneUser == NULL)
	{
		nlwarning("CDynWater: the scene is not a CSceneUser");
		return false;
	}

	CScene &internalScene = sceneUser->getScene();
	if (!createShape(internalScene))
		return false;

	m_instance = internalScene.createInstance(DynWaterShapeName);
	if (m_instance == NULL)
	{
		nlwarning("CDynWater: cannot instantiate the water shape '%s'", DynWaterShapeName);
		return false;
	}

	// The authored pond placement is meaningless for the world ocean: place a
	// single flat surface at the shared dyn water plane. The instance origin is
	// the world origin while the quad spans the horizon, so disable the
	// per-shape distance cull that the scene copied from the stock pond.
	m_instance->setDistMax(1e9f);
	m_instance->setPos(CVector(0.f, 0.f, getLevelZ()));
	m_instance->setRotQuat(CQuat::Identity);
	m_instance->setScale(CVector(1.f, 1.f, 1.f));
	if (!m_visible)
		m_instance->hide();

	m_scene = scene;
	nlinfo("CDynWater: world ocean surface created at z=%.3f m from '%s'",
		getLevelZ(), m_sourceShapeName.c_str());
	return true;
}

void CDynWater::release()
{
	destroyInstance();
	m_scene = NULL;
}

bool CDynWater::createShape(CScene &scene)
{
	CShapeBank *shapeBank = scene.getShapeBank();
	if (shapeBank == NULL)
	{
		nlwarning("CDynWater: the scene has no shape bank");
		return false;
	}

	CWaterShape *waterShape = NULL;

	// Reuse the dyn shape if a previous init already registered it.
	IShape *existing = shapeBank->getShape(DynWaterShapeName);
	if (existing != NULL)
	{
		waterShape = dynamic_cast<CWaterShape *>(existing);
		if (waterShape == NULL)
		{
			nlwarning("CDynWater: the bank shape '%s' is not a CWaterShape", DynWaterShapeName);
			return false;
		}
	}
	else
	{
		for (sint32 i = 0; StockWaterShapeCandidates[i] != NULL; ++i)
		{
			IShape *shape = loadShapeFile(StockWaterShapeCandidates[i]);
			if (shape == NULL)
				continue;

			CWaterShape *candidate = dynamic_cast<CWaterShape *>(shape);
			if (candidate == NULL)
			{
				delete shape;
				continue;
			}

			// The bank takes a reference; the shape lives for the session.
			shapeBank->add(DynWaterShapeName, candidate);
			waterShape = candidate;
			m_sourceShapeName = StockWaterShapeCandidates[i];
			nlinfo("CDynWater: cloned stock water shape '%s' as '%s'",
				m_sourceShapeName.c_str(), DynWaterShapeName);
			break;
		}
	}

	if (waterShape == NULL)
	{
		if (!m_loggedFailure)
		{
			nlwarning("CDynWater: no stock water shape reachable through CPath; "
				"the dyn water surface stays disabled");
			m_loggedFailure = true;
		}
		return false;
	}

	// Replace the authored pond polygon by one world-anchored quad.
	CPolygon2D quad;
	quad.Vertices.resize(4);
	quad.Vertices[0].set(-OceanHalfExtent, -OceanHalfExtent);
	quad.Vertices[1].set( OceanHalfExtent, -OceanHalfExtent);
	quad.Vertices[2].set( OceanHalfExtent,  OceanHalfExtent);
	quad.Vertices[3].set(-OceanHalfExtent,  OceanHalfExtent);
	waterShape->setShape(quad);

	// The dyn client has no CWaterMap and no scene-wide water env map: keep
	// the stock shape's own env map and disable the features that need them.
	waterShape->enableSplash(false);
	waterShape->enableRealtimeReflection(false);
	waterShape->setUseSceneWaterEnvMap(0, false);
	waterShape->setUseSceneWaterEnvMap(1, false);
	return true;
}

void CDynWater::destroyInstance()
{
	if (m_instance == NULL)
		return;

	if (m_scene != NULL)
	{
		CSceneUser *sceneUser = dynamic_cast<CSceneUser *>(m_scene);
		if (sceneUser != NULL)
			sceneUser->getScene().deleteModel(m_instance);
	}
	m_instance = NULL;
}

namespace
{
	// Current continent as a dyn continent, or NULL in legacy sessions.
	CDynWater *activeDynWater()
	{
		CContinent *continent = ContinentMngr.cur();
		if (continent == NULL)
			return NULL;

		CDynContinent *dynContinent = dynamic_cast<CDynContinent *>(continent);
		if (dynContinent == NULL)
			return NULL;

		return &dynContinent->getWater();
	}

	void logWaterState(CDynWater &water)
	{
		nlinfo("DYNWATER: active=%d visible=%d level=%.3f m offset=%.3f m source=%s",
			(int)water.isActive(), (int)water.isVisible(), water.getLevelZ(),
			water.getLevelZ() - DynWater::planeWorldZ(),
			water.getSourceShapeName().empty() ? "(not created yet)" : water.getSourceShapeName().c_str());
	}
}

// Debug command. Registered from here rather than from interface_v3/commands.cpp
// so the dynworld scene headers stay out of the client command translation
// unit, following the other dyn_* probe commands.
NLMISC_COMMAND(dyn_water, "Query/tune the dyn water surface",
	"[state | on | off | toggle | offset <m>]")
{
	CDynWater *water = activeDynWater();
	if (water == NULL)
	{
		nlinfo("DYNWATER: no dyn continent is selected (not in a dyn world session)");
		return true;
	}

	const std::string sub = args.empty() ? "state" : NLMISC::toLower(args[0]);

	if (sub == "state")
	{
		logWaterState(*water);
		return true;
	}

	if (sub == "on" || sub == "off" || sub == "toggle")
	{
		bool visible = water->isVisible();
		if (sub == "on")
			visible = true;
		else if (sub == "off")
			visible = false;
		else
			visible = !visible;

		water->setVisible(visible);
		nlinfo("DYNWATER: surface %s", visible ? "shown" : "hidden");
		return true;
	}

	if (sub == "offset")
	{
		float offset = 0.f;
		if (args.size() < 2 || !fromString(args[1], offset))
		{
			nlinfo("DYNWATER: usage: dyn_water offset <m> (current %.3f m, level %.3f m)",
				water->getLevelZ() - DynWater::planeWorldZ(), water->getLevelZ());
			return true;
		}

		water->setRenderOffsetZ(offset);
		nlinfo("DYNWATER: render offset set to %.3f m (surface at %.3f m; "
			"gameplay water level is unchanged at %.3f m)",
			offset, water->getLevelZ(), DynWater::planeWorldZ());
		return true;
	}

	nlinfo("DYNWATER: usage: dyn_water [state | on | off | toggle | offset <m>]");
	return true;
}
