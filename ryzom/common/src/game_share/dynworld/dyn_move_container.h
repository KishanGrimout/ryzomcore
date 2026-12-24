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
#include "dyn_global_retriever.h"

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
		// DYN-PACS grid fix (issue #27): see initDynGrid().
		initDynGrid();
	}

	/// Init the container with a global retriever
	CDynMoveContainer (CDynGlobalRetriever* retriever, uint widthCellCount, uint heightCellCount, double primitiveMaxSize,
		uint8 numWorldImage, uint maxIteration, uint otSize)
		: NLPACS::CMoveContainer(retriever, widthCellCount, heightCellCount, primitiveMaxSize, numWorldImage, maxIteration, otSize)
	{
		// DYN-PACS grid fix (issue #27): see initDynGrid().
		initDynGrid();
	}

	/// Destructor
	virtual ~CDynMoveContainer () {}

	// DYN-PACS (GitHub issue #27, docs/DYNWORLD_FLORA_PACS_COLLISION_PLAN.md,
	// knowledge in docs/DynFlora.md 11): the dyn global retriever never adds
	// instances, so its bbox stays Null (-FLT_MAX). The stock grid math then
	// computes cell indices through an int overflow and the cell loops never
	// run: no primitive is ever inserted into a cell and prim-vs-prim
	// collision is inert (found live 2026-12-23: flora prims were created
	// correctly and the player prim moved through PACS, but nothing ever
	// blocked - the cell lists were empty). Give the container a large fixed
	// grid covering the dyn world; the X-sorted cell lists self-limit the
	// collision scan (_PrimitiveMaxSize), so large cells are correct and cheap.
	void initDynGrid()
	{
		_Xmin = -1000000.0;
		_Ymin = -1000000.0;
		_Xmax = 1000000.0;
		_Ymax = 1000000.0;
		_CellWidth = (_Xmax - _Xmin) / (double)_CellCountWidth;
		_CellHeight = (_Ymax - _Ymin) / (double)_CellCountHeight;
		// The left X-walk bound needs >= 2x the largest flora prim radius
		// (scaled big flora reaches ~30 m); stock uses
		// RYZOM_PACS_PRIMITIVE_SIZE_MAX (40) - 100 covers the dyn scale range.
		_PrimitiveMaxSize = 100.0;
	}

};


#endif // CL_DYN_MOVE_CONTAINER_H

/* End of move_container.h */
