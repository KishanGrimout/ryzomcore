// DynWorld - user landmarks of the in-game map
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

#ifndef DYN_MINIMAP_LANDMARKS_H
#define DYN_MINIMAP_LANDMARKS_H

#include "nel/misc/types_nl.h"
#include "nel/misc/ucstring.h"

#include <string>
#include <vector>

namespace NLMISC
{
	class IStream;
}

// ***************************************************************************
/**
 * User landmarks of the dyn minimap.
 *
 * The stock landmark model hangs off CContinent::UserLandMarks and cannot be
 * used in a dyn session (there is no continent). This store keeps the same
 * information (world position, title, CUserLandMark type) in a per-shard file
 * next to the tile store, so the dyn map gets persistent landmarks without
 * inventing a fake continent.
 *
 * The file is loaded by CDynMinimapCapture::scanStore(), i.e. after ShardId is
 * known, the same gate as the tile store. Saves are synchronous: a landmark
 * edit is a rare user action and losing it to a crash would be worse than a
 * one-off file write on the render thread.
 */
class CDynMinimapLandmarks
{
public:
	struct SLandmark
	{
		double X;
		double Y;
		ucstring Title;
		uint8 Type;

		SLandmark() : X(0.0), Y(0.0), Type(0) {}
		void serial(NLMISC::IStream &f);
	};

	/// Upper bound of the markers the view has to create and hit-test. The
	/// stock continent store has no enforced limit either; this only keeps a
	/// corrupt file from freezing the UI.
	enum { MaxLandmarks = 128 };

	CDynMinimapLandmarks();

	/// Load the landmarks of \a storeDir. Called once the shard is known and
	/// the tile store is scanned; a subsequent call for the same directory is
	/// a no-op. A missing file is a valid empty store.
	void load(const std::string &storeDir);
	/// Write the landmarks to the directory remembered by load(). No-op when
	/// the store was never resolved (pre-login).
	void save();

	bool isLoaded() const { return _Loaded; }
	uint size() const { return (uint)_Landmarks.size(); }
	bool empty() const { return _Landmarks.empty(); }
	const SLandmark &at(uint index) const { return _Landmarks[index]; }
	const std::vector<SLandmark> &landmarks() const { return _Landmarks; }

	/// Append a landmark; returns its index, or -1 when the store is not
	/// loaded or full.
	sint32 add(double x, double y, const ucstring &title, uint8 type);
	/// Update the title/type of \a index; false when out of range.
	bool update(uint index, const ucstring &title, uint8 type);
	/// Remove \a index; false when out of range.
	bool remove(uint index);

	/// Bumped on every content change, so a view can rebuild its markers.
	uint getRevision() const { return _Revision; }
	const std::string &getStoreDir() const { return _StoreDir; }

private:
	void markChanged();

	std::string _StoreDir;
	std::vector<SLandmark> _Landmarks;
	bool _Loaded;
	uint _Revision;
};

// ***************************************************************************
/// The client's single dyn landmark store (same lifetime model as the tile
/// store: deliberately never destroyed).
CDynMinimapLandmarks& dynMinimapLandmarks();

#endif // DYN_MINIMAP_LANDMARKS_H
