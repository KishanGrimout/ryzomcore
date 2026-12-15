// DynWorld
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

#include "environment_definition.h"

#include "nel/misc/common.h"

#include <cmath>

using namespace NLMISC;

namespace
{

/// Parses one `key=value` attribute of a flora-list entry. Returns false on
/// an unknown key or bad value (the entry keeps its defaults for it) and
/// logs once per list, not per plant.
bool parseFloraAttribute(const std::string& key, const std::string& value, CFloraEntry& entry, const char* varName, uint index)
{
	if (key == "w")
	{
		float weight;
		if (NLMISC::fromString(value, weight) && weight > 0.f)
		{
			entry.Weight = weight;
			return true;
		}
	}
	else if (key == "onwater")
	{
		if (value == "surface") { entry.OnWaterSurface = true; return true; }
		if (value == "bed") { entry.OnWaterSurface = false; return true; }
	}
	else if (key == "smin" || key == "smax")
	{
		float scale;
		if (NLMISC::fromString(value, scale) && scale > 0.f)
		{
			if (key == "smin")
				entry.ScaleMin = scale;
			else
				entry.ScaleMax = scale;
			return true;
		}
	}
	else if (key == "footprint")
	{
		float radius;
		if (NLMISC::fromString(value, radius) && std::isfinite(radius) && radius >= 0.f)
		{
			entry.FootprintRadius = radius;
			return true;
		}
	}
	nlwarning("CEnvironmentDefinition: bad attribute '%s=%s' in flora var '%s' entry %u (ignored)",
		key.c_str(), value.c_str(), varName, index);
	return false;
}

}

void CEnvironmentDefinition::parseFloraList(const char* varName, std::vector<CFloraEntry>& entries, std::vector<uint32>& sheetIds)
{
	// A missing mandatory var throws out of initialize() on purpose (the
	// legacy BigFlora/SmallFlora trap, docs/DynFlora.md 1); the caller wraps
	// the optional WaterFlora list in its own try.
	// NOTE: when any entry of the list carries attributes, EVERY entry must
	// be quoted ("101", "202 w=0.5"). The NeL cfg parser types a list after
	// its first element: a leading bare integer makes the var T_INT and each
	// quoted string is converted to an int by cf_setVar, silently dropping
	// the attributes. All-bare-id lists (the existing cfgs) stay T_INT and
	// keep the legacy behavior byte-identical.
	CConfigFile::CVar& var = m_config.getVar(varName);
	entries.clear();
	sheetIds.clear();
	entries.reserve(var.size());
	sheetIds.reserve(var.size());
	for (sint i = 0; i < var.size(); ++i)
	{
		// Entries are plain ids ("9008") or id + attributes ("9008 w=0.6",
		// quoted in the cfg). asInt() would choke on the attributes, so read
		// the raw string and tokenize.
		std::string value = var.asString(i);
		CFloraEntry entry;
		bool bad = false;
		std::string::size_type pos = 0;
		// First token: the sheet id.
		while (pos < value.size() && isspace((unsigned char)value[pos])) ++pos;
		std::string::size_type end = pos;
		while (end < value.size() && !isspace((unsigned char)value[end])) ++end;
		if (pos == end || !NLMISC::fromString(value.substr(pos, end - pos), entry.SheetId))
		{
			bad = true;
		}
		else
		{
			// Remaining tokens: key=value attributes.
			while (!bad)
			{
				while (end < value.size() && isspace((unsigned char)value[end])) ++end;
				pos = end;
				while (end < value.size() && !isspace((unsigned char)value[end])) ++end;
				if (pos == end)
					break;
				const std::string token = value.substr(pos, end - pos);
				const std::string::size_type eq = token.find('=');
				if (eq == std::string::npos ||
					!parseFloraAttribute(token.substr(0, eq), token.substr(eq + 1), entry, varName, (uint)i))
				{
					bad = true;
				}
			}
		}
		if (bad)
		{
			// Refuse the whole entry: an unresolvable sheet id plants an empty
			// spot (docs/DynFlora.md 1), keep the list clean instead.
			nlwarning("CEnvironmentDefinition: bad flora entry '%s' in var '%s' (entry %u, skipped)", value.c_str(), varName, (uint)i);
			continue;
		}
		entries.push_back(entry);
		sheetIds.push_back(entry.SheetId);
	}
}

void CEnvironmentDefinition::initialize(const char* defFilename)
{
	try
	{
		m_config.load(defFilename, true);

		{
			CConfigFile::CVar& nameVar = m_config.getVar("Name");
			m_name = nameVar.asString();
		}

		{
			CConfigFile::CVar& idVar = m_config.getVar("Id");
			m_id = idVar.asInt();
		}

		{
			CConfigFile::CVar& idVar = m_config.getVar("DefaultSoil");
			m_defaultSoilName = idVar.asString();
			m_defaultSoilId = (uint)-1;
		}

		m_mapgenParams.load(m_config);

		parseFloraList("BigFlora", m_bigFlora, m_bigFloraSheetIds);
		parseFloraList("SmallFlora", m_smallFlora, m_smallFloraSheetIds);

		// Optional underwater flora list. Environments that declare none plant
		// no big flora on flooded columns; flooded columns of an environment
		// that declares one plant from this list instead of BigFlora
		// (docs/DynWater.md).
		try
		{
			parseFloraList("WaterFlora", m_waterFlora, m_waterFloraSheetIds);
		}
		catch (...) {}

		// Optional placement parameters (docs/DYNWORLD_FLORA_PARAMS_PLAN.md
		// D2/D8). Each parsed independently so a missing var skips nothing;
		// the member defaults are the pre-plan hardcoded values.
		try
		{
			CConfigFile::CVar& var = m_config.getVar("BigFloraDensity");
			m_bigFloraDensityMin = var.asFloat(0);
			m_bigFloraDensityMax = var.asFloat(1);
		}
		catch (...) {}

		try
		{
			CConfigFile::CVar& var = m_config.getVar("SmallFloraDensity");
			m_smallFloraDensityMin = var.asFloat(0);
			m_smallFloraDensityMax = var.asFloat(1);
		}
		catch (...) {}

		try
		{
			m_floraScaleMin = m_config.getVar("FloraScaleMin").asFloat();
		}
		catch (...) {}

		try
		{
			m_floraScaleMax = m_config.getVar("FloraScaleMax").asFloat();
		}
		catch (...) {}

		try
		{
			CConfigFile::CVar& var = m_config.getVar("WaterFloraDepth");
			m_waterFloraDepthMin = var.asInt(0);
			m_waterFloraDepthMax = var.asInt(1);
		}
		catch (...) {}

		try
		{
			m_waterFloraPutOnWater = m_config.getVar("WaterFloraPutOnWater").asInt() != 0;
		}
		catch (...) {}

		// Optional micro-life ambient FX list + noise-gate threshold
		// (docs/DYNWORLD_FLORA_PARAMS_PLAN.md D6). Optional: cfgs without
		// it keep an empty list (no ambient FX in that environment).
		try
		{
			parseFloraList("MicroLife", m_microLife, m_microLifeSheetIds);
		}
		catch (...) {}

		try
		{
			m_microLifeThreshold = m_config.getVar("MicroLifeThreshold").asFloat();
		}
		catch (...) {}

		// Optional microvegetation data references. Each is parsed
		// independently so a missing var skips nothing (older cfgs, or
		// environments that plant nothing, stay empty/-1).
		try
		{
			m_vegetBankFile = m_config.getVar("VegetBank").asString();
		}
		catch (...) {}

		try
		{
			m_vegetAtlasName = m_config.getVar("VegetAtlas").asString();
		}
		catch (...) {}

		try
		{
			m_vegetAtlasQuarter = m_config.getVar("VegetAtlasQuarter").asInt();
		}
		catch (...) {}
	}
	catch (...)
	{ }
}

const CFloraEntry* CEnvironmentDefinition::findFloraEntry(uint32 sheetId) const
{
	for (const CFloraEntry& entry : m_waterFlora)
		if (entry.SheetId == sheetId)
			return &entry;
	for (const CFloraEntry& entry : m_bigFlora)
		if (entry.SheetId == sheetId)
			return &entry;
	for (const CFloraEntry& entry : m_smallFlora)
		if (entry.SheetId == sheetId)
			return &entry;
	for (const CFloraEntry& entry : m_microLife)
		if (entry.SheetId == sheetId)
			return &entry;
	return nullptr;
}

float CEnvironmentDefinition::getMinGroundHeight() const
{
	return m_mapgenParams.np_terrain_base.offset - m_mapgenParams.np_terrain_base.scale + m_mapgenParams.np_soil.offset - m_mapgenParams.np_soil.scale;
}

float CEnvironmentDefinition::getMaxGroundHeight() const
{
	return m_mapgenParams.np_terrain_higher.offset + m_mapgenParams.np_terrain_higher.scale + m_mapgenParams.np_soil.offset + m_mapgenParams.np_soil.scale;
}
