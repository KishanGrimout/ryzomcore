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

#ifndef CL_DYN_WATER_H
#define CL_DYN_WATER_H

#include <string>

namespace NL3D
{
	class CScene;
	class CTransformShape;
	class UScene;
}

/**
 * Client-side dyn water surface.
 *
 * Owns the rendered water surface for the dyn world. Step 1 renders the world
 * ocean as one flat stock water shape (CWaterShape) placed at the shared dyn
 * water plane (DynWater::planeWorldZ()); the water voxels themselves are
 * generated on the common side and never extracted as terrain.
 *
 * The manager keeps the geometry source isolated (one world-anchored quad
 * today, a generated water-surface mesh later) so the shading/scene
 * integration does not have to change when lakes/ponds are added.
 *
 * \see docs/DYNWORLD_WATER_PLAN.md, docs/DynWater.md
 */
class CDynWater
{
public:
	CDynWater();
	~CDynWater();

	/// Create the water surface in the given scene. Idempotent.
	bool init(NL3D::UScene *scene);

	/// Remove the surface instance. The shape stays in the scene shape bank.
	void release();

	/// True while a surface instance is alive in the scene.
	bool isActive() const { return m_instance != NULL; }

	/// World Z of the rendered water plane, in metres.
	float getLevelZ() const;

	/// Render-only vertical offset added to the shared water plane, in metres.
	/// Gameplay (water voxels, `isWaterPosition`) keeps using the shared level;
	/// this exists to eyeball the surface against the terrain.
	void setRenderOffsetZ(float offsetZ);

	/// Show/hide the surface instance without removing it.
	void setVisible(bool visible);
	bool isVisible() const { return m_visible; }

	/// Name of the stock water shape the surface was cloned from ("" before init).
	const std::string &getSourceShapeName() const { return m_sourceShapeName; }

private:
	bool createShape(NL3D::CScene &scene);
	void destroyInstance();

	NL3D::UScene *m_scene;
	NL3D::CTransformShape *m_instance;
	std::string m_sourceShapeName;
	float m_renderOffsetZ;
	bool m_visible;
	bool m_loggedFailure;
};

#endif // CL_DYN_WATER_H
