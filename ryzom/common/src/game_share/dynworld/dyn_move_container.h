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

#ifndef CL_DYN_MOVE_CONTAINER_H
#define CL_DYN_MOVE_CONTAINER_H

#include "nel/pacs/move_container.h"
#include "nel/pacs/move_primitive.h"
#include "nel/pacs/primitive_world_image.h"
#include "dyn_global_retriever.h"

#include <vector>

/**
 * A container for movable objects -> for dyn world
 * Some constraints:
 * * The move bounding box must be lower than the cell size
 *
 * \author Kishan Grimout
 * \date 2014
 */

class CDynMoveContainer: public NLPACS::CMoveContainer
{
	friend class CMovePrimitive;
	friend class CPrimitiveWorldImage;
public:
	/// Constructor
	CDynMoveContainer (double xmin, double ymin, double xmax, double ymax, uint widthCellCount, uint heightCellCount, double primitiveMaxSize,
		uint8 numWorldImage, uint maxIteration, uint otSize)
		: NLPACS::CMoveContainer (xmin, ymin, xmax, ymax, widthCellCount, heightCellCount, primitiveMaxSize, numWorldImage, maxIteration, otSize)
	{
		// Cells size override
		_CellWidth = 16.;
		_CellHeight = 16.;
	}

	/// Init the container with a global retriever
	CDynMoveContainer (CDynGlobalRetriever* retriever, uint widthCellCount, uint heightCellCount, double primitiveMaxSize,
		uint8 numWorldImage, uint maxIteration, uint otSize)
		: NLPACS::CMoveContainer(retriever, widthCellCount, heightCellCount, primitiveMaxSize, numWorldImage, maxIteration, otSize)
	{
		// Cells size override
		_CellWidth = 16.;
		_CellHeight = 16.;
	}

	/// Destructor
	virtual ~CDynMoveContainer () {}

	// DYN-PACS (GitHub issue #27, docs/DYNWORLD_FLORA_PACS_COLLISION_PLAN.md):
	// Stock CMoveContainer::evalAllCollisions skips all prim-vs-prim evaluation
	// when the moving primitive's own CollisionMask is 0, and the dynamic
	// collision reaction (CPrimitiveWorldImage::reaction) keeps the full speed
	// for a DoNothing reaction type. Entity primitives keep CollisionMask =
	// MaskColNone and a DoNothing reaction outside combat (player_cl.cpp /
	// entity_cl.cpp initPrimitive; UsePACSForAll is off in the sandbox config),
	// so dyn flora prims never block the player even with their masks fixed.
	// For dynamic world images only, temporarily give the modified collisionable
	// primitives a neutral non-zero mask bit (FloraEvalMaskBit) and Slide instead
	// of DoNothing; the pair mask test then lets only the flora prims pair (their
	// CollisionMask was OR-ed with the character bits in
	// CDynInstanceGroupUser::createPrimsForInstance), so the player is stopped /
	// slid by the plant cylinder. Properties are restored right after the base
	// evaluation. Static world images are left untouched (flora prim
	// add/remove keeps the stock skip behavior), and non-collisionable prims
	// (server entities) are never adjusted.
	void evalCollision (double deltaTime, uint8 worldImage) NL_OVERRIDE
	{
		struct TSavedPrim
		{
			NLPACS::CMovePrimitive *Prim;
			NLPACS::UMovePrimitive::TCollisionMask Mask;
			NLPACS::UMovePrimitive::TReaction Reaction;
		};
		std::vector<TSavedPrim> saved;

		const bool dynamicWI = _StaticWorldImage.find (worldImage) == _StaticWorldImage.end();
		if (dynamicWI)
		{
			// Mirror evalAllCollisions' modified-list iteration.
			for (NLPACS::CMovePrimitive *prim = _ChangedRoot[worldImage]; prim != nullptr; )
			{
				NLPACS::CPrimitiveWorldImage *wI = prim->isNonCollisionable()
					? prim->getWorldImage (0) : prim->getWorldImage (worldImage);
				if (prim->isCollisionable() && prim->getCollisionMask() == 0)
				{
					TSavedPrim s = { prim, prim->getCollisionMask(), prim->getReactionType() };
					saved.push_back (s);
					prim->setCollisionMask (FloraEvalMaskBit);
					if (prim->getReactionType() == NLPACS::UMovePrimitive::DoNothing)
						prim->setReactionType (NLPACS::UMovePrimitive::Slide);
				}
				prim = wI->getNextModified ();
			}
		}

		NLPACS::CMoveContainer::evalCollision (deltaTime, worldImage);

		for (size_t i = 0; i < saved.size(); ++i)
		{
			saved[i].Prim->setCollisionMask (saved[i].Mask);
			saved[i].Prim->setReactionType (saved[i].Reaction);
		}
	}

	// DYN-PACS (issue #27): neutral non-zero collision mask bit used to open
	// the stock evalAllCollisions gate for zero-mask moving primitives. It
	// mirrors the client's MaskColDoor (pacs_client.h): no entity primitive
	// uses this bit in its occlusion mask (entities use MaskColNone /
	// MaskColPlayer / MaskColNpc), so no entity-vs-entity pair is created -
	// only the flora prims pair, through the character bits OR-ed into their
	// CollisionMask by CDynInstanceGroupUser::createPrimsForInstance.
	enum EDynFloraEval { FloraEvalMaskBit = 0x4 };

};


#endif // CL_DYN_MOVE_CONTAINER_H

/* End of move_container.h */
