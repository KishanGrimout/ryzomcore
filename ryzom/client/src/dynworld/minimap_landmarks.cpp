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

#include "stdpch.h"

#include "dynworld/minimap_landmarks.h"

#include "nel/misc/file.h"
#include "nel/misc/stream.h"

using namespace NLMISC;

// File header: a magic + a version, so a future format change can discard the
// old file instead of misreading it. The landmark list follows, one record per
// entry (world x/y as doubles: dyn positions are large, a float loses meters).
static const uint32 LandmarksFileMagic = 0x4C4D4E44; // 'DNML'
static const uint32 LandmarksFileVersion = 1;
static const char *LandmarksFileName = "landmarks";

// ***************************************************************************

void CDynMinimapLandmarks::SLandmark::serial(NLMISC::IStream &f)
{
	f.serial(X);
	f.serial(Y);
	f.serial(Title);
	f.serial(Type);
}

// ***************************************************************************

CDynMinimapLandmarks::CDynMinimapLandmarks()
: _Loaded(false)
, _Revision(0)
{
}

// ***************************************************************************

void CDynMinimapLandmarks::markChanged()
{
	++_Revision;
	if (_Revision == 0)
		_Revision = 1;
}

// ***************************************************************************

void CDynMinimapLandmarks::load(const std::string &storeDir)
{
	// Before login there is no shard directory: nothing to load, and the store
	// must not look "loaded" (an edit would then be accepted and never saved).
	if (storeDir.empty())
		return;

	// scanStore() runs again after a landscape reload; keep the in-memory
	// content (which is saved on every edit) instead of re-reading it.
	if (_Loaded && _StoreDir == storeDir)
		return;

	_StoreDir = storeDir;
	_Loaded = true;
	_Landmarks.clear();

	const std::string path = storeDir + LandmarksFileName;
	CIFile file;
	if (!file.open(path))
	{
		// No landmark file yet is the normal first-visit case.
		markChanged();
		return;
	}

	try
	{
		uint32 magic = 0;
		uint32 version = 0;
		uint32 count = 0;
		file.serial(magic);
		file.serial(version);
		file.serial(count);
		if (magic != LandmarksFileMagic)
		{
			nlwarning("DYNMINI: '%s' is not a landmark file", path.c_str());
		}
		else if (version != LandmarksFileVersion)
		{
			nlwarning("DYNMINI: '%s' has unsupported version %u", path.c_str(), version);
		}
		else
		{
			if (count > (uint32)MaxLandmarks)
			{
				nlwarning("DYNMINI: '%s' has %u landmarks, keeping the first %u",
					path.c_str(), count, (uint32)MaxLandmarks);
				count = (uint32)MaxLandmarks;
			}
			_Landmarks.reserve(count);
			for (uint32 i = 0; i < count; ++i)
			{
				SLandmark landmark;
				landmark.serial(file);
				_Landmarks.push_back(landmark);
			}
			nlinfo("DYNMINI: %u user landmarks loaded from '%s'",
				(uint)_Landmarks.size(), path.c_str());
		}
	}
	catch (const NLMISC::Exception &e)
	{
		nlwarning("DYNMINI: cannot read '%s': %s", path.c_str(), e.what());
		_Landmarks.clear();
	}
	file.close();

	markChanged();
}

// ***************************************************************************

void CDynMinimapLandmarks::save()
{
	if (_StoreDir.empty())
	{
		nlwarning("DYNMINI: cannot save user landmarks before the shard is known");
		return;
	}

	CFile::createDirectoryTree(_StoreDir);
	if (!CFile::isDirectory(_StoreDir))
	{
		nlwarning("DYNMINI: cannot create the landmark store '%s'", _StoreDir.c_str());
		return;
	}

	// Temporary file + replace, like the tile store: a crash mid-write leaves
	// the previous landmark list intact.
	const std::string path = _StoreDir + LandmarksFileName;
	std::string tempName;
	CFile::getTemporaryOutputFilename(path, tempName);
	COFile file;
	if (!file.open(tempName))
	{
		nlwarning("DYNMINI: cannot open '%s' for writing", tempName.c_str());
		return;
	}

	bool ok = true;
	try
	{
		uint32 magic = LandmarksFileMagic;
		uint32 version = LandmarksFileVersion;
		uint32 count = (uint32)_Landmarks.size();
		file.serial(magic);
		file.serial(version);
		file.serial(count);
		for (uint32 i = 0; i < count; ++i)
			_Landmarks[i].serial(file);
	}
	catch (const NLMISC::Exception &e)
	{
		nlwarning("DYNMINI: cannot write '%s': %s", tempName.c_str(), e.what());
		ok = false;
	}
	file.close();

	if (!ok)
	{
		CFile::deleteFile(tempName);
		return;
	}

	if (!CFile::replaceFile(path, tempName))
	{
		nlwarning("DYNMINI: cannot replace '%s'", path.c_str());
		CFile::deleteFile(tempName);
	}
}

// ***************************************************************************

sint32 CDynMinimapLandmarks::add(double x, double y, const ucstring &title, uint8 type)
{
	if (!_Loaded || _Landmarks.size() >= (size_t)MaxLandmarks)
		return -1;

	SLandmark landmark;
	landmark.X = x;
	landmark.Y = y;
	landmark.Title = title;
	landmark.Type = type;
	_Landmarks.push_back(landmark);
	markChanged();
	return (sint32)_Landmarks.size() - 1;
}

// ***************************************************************************

bool CDynMinimapLandmarks::update(uint index, const ucstring &title, uint8 type)
{
	if (index >= _Landmarks.size())
		return false;

	_Landmarks[index].Title = title;
	_Landmarks[index].Type = type;
	markChanged();
	return true;
}

// ***************************************************************************

bool CDynMinimapLandmarks::remove(uint index)
{
	if (index >= _Landmarks.size())
		return false;

	_Landmarks.erase(_Landmarks.begin() + index);
	markChanged();
	return true;
}

// ***************************************************************************

CDynMinimapLandmarks& dynMinimapLandmarks()
{
	// Same lifetime model as the tile store: the landmarks outlive interface
	// teardown and must not depend on static destruction order.
	static CDynMinimapLandmarks *store = new CDynMinimapLandmarks();
	return *store;
}
