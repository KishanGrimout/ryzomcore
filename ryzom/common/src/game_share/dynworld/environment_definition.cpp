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

#include <algorithm>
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
		if (value == "no") { entry.WaterMode = EFloraWaterMode::None; return true; }
		if (value == "surface") { entry.WaterMode = EFloraWaterMode::Surface; return true; }
		if (value == "bed") { entry.WaterMode = EFloraWaterMode::Bed; return true; }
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

/// Normalizes a microvegetation shape name for whitelist matching:
/// trims whitespace, strips an optional ".veget" suffix and folds ASCII case.
std::string normalizeVegetShapeName(const std::string& name)
{
	std::string::size_type begin = 0, end = name.size();
	while (begin < end && isspace((unsigned char)name[begin])) ++begin;
	while (end > begin && isspace((unsigned char)name[end - 1])) --end;
	std::string normalized = name.substr(begin, end - begin);
	if (normalized.size() >= 6)
	{
		const std::string tail = normalized.substr(normalized.size() - 6);
		if (NLMISC::toLowerAscii(tail) == ".veget")
			normalized.resize(normalized.size() - 6);
	}
	return NLMISC::toLowerAscii(normalized);
}

void parseVegetShapeList(NLMISC::CConfigFile::CVar& var, std::vector<std::string>& out)
{
	out.clear();
	out.reserve(var.size());
	for (sint i = 0; i < var.size(); ++i)
	{
		std::string name = var.asString(i);
		std::string::size_type begin = 0, end = name.size();
		while (begin < end && isspace((unsigned char)name[begin])) ++begin;
		while (end > begin && isspace((unsigned char)name[end - 1])) --end;
		if (end > begin)
			out.push_back(name.substr(begin, end - begin));
	}
}

bool parseFiniteFloat(const std::string& value, float& out)
{
	return NLMISC::fromString(value, out) && std::isfinite(out);
}

bool parseFloatRange(const std::string& value, float& outMin, float& outMax)
{
	const std::string::size_type sep = value.find("..");
	if (sep == std::string::npos || sep == 0 || sep + 2 >= value.size())
		return false;
	if (value.find("..", sep + 2) != std::string::npos)
		return false;
	return parseFiniteFloat(value.substr(0, sep), outMin)
		&& parseFiniteFloat(value.substr(sep + 2), outMax);
}

/// Parses one `key=value` attribute of a `Veget` rule entry. Returns false
/// on an unknown key (slope/slope_blend included: slope control comes from
/// the stock desc angle modulation, not the cfg) or out-of-range/malformed
/// value (the entry is skipped).
bool parseVegetRuleAttribute(const std::string& key, const std::string& value, CVegetRule& rule)
{
	if (key == "height")
	{
		float minHeight, maxHeight;
		if (!parseFloatRange(value, minHeight, maxHeight))
			return false;
		if (minHeight > maxHeight)
			return false;
		if (minHeight == maxHeight)
			nlwarning("CEnvironmentDefinition: degenerate Veget height range %g..%g (single-height slice)",
				minHeight, maxHeight);
		rule.HasHeight = true;
		rule.HeightMin = minHeight;
		rule.HeightMax = maxHeight;
		return true;
	}
	if (key == "density")
	{
		float density;
		if (!parseFiniteFloat(value, density) || !(density > 0.f))
			return false;
		rule.Density = density;
		return true;
	}
	return false;
}

} // namespace

float evaluateVegetRuleWeight(const CVegetRule& rule, float heightRelativeToWater)
{
	if (rule.HasHeight && (heightRelativeToWater < rule.HeightMin || heightRelativeToWater > rule.HeightMax))
		return 0.f;
	return 1.f;
}

bool vegetRuleOverlapsHeightRange(const CVegetRule& rule, float heightMinRel, float heightMaxRel)
{
	if (!rule.HasHeight)
		return true;
	return !(heightMaxRel < rule.HeightMin || heightMinRel > rule.HeightMax);
}

void CEnvironmentDefinition::parseFloraList(const char* varName, std::vector<CFloraEntry>& entries, std::vector<uint32>& sheetIds)
{
	// A missing mandatory var throws out of initialize() on purpose (the
	// legacy BigFlora/SmallFlora trap, docs/DynFlora.md 1); optional lists
	// (MicroLife) are wrapped in their own try.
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

void CEnvironmentDefinition::parseVegetRuleList(NLMISC::CConfigFile::CVar& var)
{
	m_vegetRules.clear();
	m_vegetRules.reserve(var.size());
	for (sint i = 0; i < var.size(); ++i)
	{
		const std::string value = var.asString(i);
		std::string::size_type pos = 0;
		const std::string::size_type size = value.size();
		while (pos < size && isspace((unsigned char)value[pos])) ++pos;
		std::string::size_type end = pos;
		while (end < size && !isspace((unsigned char)value[end])) ++end;

		CVegetRule rule;
		bool bad = (pos == end);
		if (!bad)
		{
			rule.ShapeName = normalizeVegetShapeName(value.substr(pos, end - pos));
			if (rule.ShapeName.empty())
				bad = true;
		}

		while (!bad)
		{
			while (end < size && isspace((unsigned char)value[end])) ++end;
			pos = end;
			while (end < size && !isspace((unsigned char)value[end])) ++end;
			if (pos == end)
				break;
			const std::string token = value.substr(pos, end - pos);
			const std::string::size_type eq = token.find('=');
			if (eq == std::string::npos || eq == 0 || eq + 1 >= token.size()
				|| !parseVegetRuleAttribute(token.substr(0, eq), token.substr(eq + 1), rule))
			{
				nlwarning("CEnvironmentDefinition: bad attribute '%s' in Veget entry '%s' (entry %u, skipped)",
					token.c_str(), value.c_str(), (uint)i);
				bad = true;
			}
		}
		if (bad)
		{
			nlwarning("CEnvironmentDefinition: bad Veget rule entry '%s' (entry %u, skipped)", value.c_str(), (uint)i);
			continue;
		}

		bool duplicate = false;
		for (const CVegetRule& existing : m_vegetRules)
		{
			if (existing.ShapeName == rule.ShapeName)
			{
				duplicate = true;
				break;
			}
		}
		if (duplicate)
		{
			nlwarning("CEnvironmentDefinition: duplicate Veget rule for shape '%s' (entry %u, skipped; first wins)",
				rule.ShapeName.c_str(), (uint)i);
			continue;
		}
		m_vegetRules.push_back(rule);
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

		// Optional diffuse texture density in pixels per metre
		// (docs/DYNWORLD_LANDSCAPE_DIFFUSE_PLAN.md D1). Absent or invalid
		// keeps the default 256 px/m (the former 256px-only look).
		try
		{
			CConfigFile::CVar& densityVar = m_config.getVar("TextureDensity");
			// Cfg integer literals parse as T_INT, decimals as T_REAL; asFloat
			// rejects T_INT (strict type check), so read each by its type.
			const float density = densityVar.Type == CConfigFile::CVar::T_INT
				? (float)densityVar.asInt()
				: densityVar.asFloat();
			if (density > 0.f)
				m_textureDensity = density;
			else
				nlwarning("CEnvironmentDefinition: invalid TextureDensity %g (must be > 0); using default %g",
					density, DefaultTextureDensity);
		}
		catch (...) {}

		// Optional microvegetation data references. Each is parsed
		// independently so a missing var skips nothing (older cfgs, or
		// environments that plant nothing, stay empty/-1).
		m_hasVegetSpeciesFilters = false;
		m_vegetAboveWater.clear();
		m_vegetUnderWater.clear();
		m_vegetFalaise.clear();
		m_hasVegetRules = false;
		m_vegetRules.clear();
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

		// Optional microvegetation species whitelists. Presence of any var
		// enables whitelist mode for the environment (empty list = plant
		// nothing for that category); none present = legacy unfiltered.
		try
		{
			parseVegetShapeList(m_config.getVar("VegetAboveWater"), m_vegetAboveWater);
			m_hasVegetSpeciesFilters = true;
		}
		catch (...) {}

		try
		{
			parseVegetShapeList(m_config.getVar("VegetUnderWater"), m_vegetUnderWater);
			m_hasVegetSpeciesFilters = true;
		}
		catch (...) {}

		try
		{
			parseVegetShapeList(m_config.getVar("VegetFalaise"), m_vegetFalaise);
			m_hasVegetSpeciesFilters = true;
		}
		catch (...) {}

		// Unified placement rules (docs/DYNWORLD_MICROVEG_RULES_PLAN.md):
		// presence of the var enables rule mode for the whole environment
		// (empty list plants nothing); it supersedes the legacy whitelists.
		try
		{
			CConfigFile::CVar& var = m_config.getVar("Veget");
			m_hasVegetRules = true;
			parseVegetRuleList(var);
			if (m_hasVegetSpeciesFilters)
				nlwarning("CEnvironmentDefinition: both 'Veget' and legacy Veget* whitelist vars are declared; the legacy whitelists are ignored");
		}
		catch (...) {}
	}
	catch (...)
	{ }
}

const std::vector<std::string>& CEnvironmentDefinition::getVegetSpeciesFilter(EVegetSurfaceCategory category) const
{
	switch (category)
	{
	case EVegetSurfaceCategory::AboveWater: return m_vegetAboveWater;
	case EVegetSurfaceCategory::UnderWater: return m_vegetUnderWater;
	case EVegetSurfaceCategory::Falaise: return m_vegetFalaise;
	default: return m_vegetAboveWater;
	}
}

bool CEnvironmentDefinition::allowsVegetSpecies(EVegetSurfaceCategory category, const std::string& shapeName) const
{
	if (!m_hasVegetSpeciesFilters)
		return true;
	const std::string normalized = normalizeVegetShapeName(shapeName);
	for (const std::string& allowed : getVegetSpeciesFilter(category))
	{
		if (normalizeVegetShapeName(allowed) == normalized)
			return true;
	}
	return false;
}

const CVegetRule* CEnvironmentDefinition::findVegetRule(const std::string& shapeName) const
{
	const std::string normalized = normalizeVegetShapeName(shapeName);
	for (const CVegetRule& rule : m_vegetRules)
	{
		if (rule.ShapeName == normalized)
			return &rule;
	}
	return nullptr;
}

const CFloraEntry* CEnvironmentDefinition::findFloraEntry(uint32 sheetId) const
{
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
