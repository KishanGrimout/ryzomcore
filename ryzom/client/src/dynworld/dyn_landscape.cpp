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

#include "dyn_landscape.h"

#include "dynworld/region_mesh.h"
#include "dynworld/dyn_continent.h"
#include "dynworld/map_client.h"
#include "dynworld/dyn_landscape_user.h"
#include "dynworld/minimap_capture.h"

#include "nel/3d/vertex_program.h"
#include "nel/3d/pixel_program.h"
#include "nel/3d/uniform_buffer_format.h"
#include "nel/3d/uniform_buffer.h"
#include "nel/3d/vegetable_manager.h"
#include "nel/3d/vegetable_shape.h"
#include "nel/3d/tile_vegetable_desc.h"
#include "nel/3d/point_light.h"
#include "nel/3d/water_reflection_manager.h"
#include "nel/3d/shadow_map.h"
#include "nel/misc/fast_floor.h"
#include "nel/misc/path.h"
#include "nel/misc/file.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "game_share/dynworld/material_library.h"
#include "game_share/dynworld/dyn_water_defs.h"
#include "game_share/dynworld/vegetation_placement.h"

using namespace std;
using namespace NLMISC;
using namespace NL3D;

static const char *DynLandscapeProgramName = "dyn_landscape";
static const char *DynLandscapeVertexProgramExt = ".vp1";
static const char *DynLandscapeFragmentProgramExt = ".arbfp1";

namespace
{
	// Hand-authored GLSL bodies loaded from data/shaders at runtime
	// (profile-neutral: see the comments in the .glsl files; the per-profile
	// #version + attribute/varying declarations below complete the sources,
	// and the GL3 driver injects the builtin/user uniform blocks).
	static const char *DynLandscapeVertexGLSLFile = "dyn_landscape_vp.glsl";
	static const char *DynLandscapeFragmentGLSLFile = "dyn_landscape_fp.glsl";

	// Shared per-draw params block, declared in BOTH GLSL stages
	// (landscapeParams: x = tighten, y = scale, z = displayFactor, w = debug;
	// landscapeLightingParams.x = explicit count of the packed dynamic point
	// lights, .y = fixed map-lighting flag for the minimap capture (the
	// production stage then ignores the real sun and the point lights and uses
	// a constant hillshade instead, so the image is time-of-day independent but
	// the relief stays readable). The
	// VP source registers it at UBBindingVertexProgram and the PP source at
	// UBBindingPixelProgram; the same CUniformBuffer is bound to both binding
	// points around the landscape draws.
	static const sint DynLandscapeMaxPointLights = 16;
	static const sint DynLandscapePointLightStride = 3 * 16; // three std140 vec4 fields
	struct CDynLandscapeUBOOffsets
	{
		sint Params;
		sint LightingParams;
		sint PointLights;
	};
	CDynLandscapeUBOOffsets s_LandscapeUBOOffsets;
	NLMISC::CSmartPtr<CUniformBufferFormat> s_LandscapeUBFormat;
	NLMISC::CSmartPtr<CUniformBuffer> s_LandscapeUB;

	void initLandscapeUBO()
	{
		if (s_LandscapeUBFormat)
			return;
		CUniformBufferFormat *fmt = new CUniformBufferFormat();
		fmt->Name = "NlDynLandscape";
		s_LandscapeUBOOffsets.Params = fmt->push("landscapeParams", CUniformBufferFormat::FloatVec4);
		s_LandscapeUBOOffsets.LightingParams = fmt->push("landscapeLightingParams", CUniformBufferFormat::FloatVec4);
		CUniformBufferFormat pointLightFormat;
		pointLightFormat.push("positionRange", CUniformBufferFormat::FloatVec4);
		pointLightFormat.push("diffuse", CUniformBufferFormat::FloatVec4);
		pointLightFormat.push("attenuation", CUniformBufferFormat::FloatVec4);
		s_LandscapeUBOOffsets.PointLights = fmt->pushStruct("landscapePointLights", "DynLandscapePointLight",
			pointLightFormat, DynLandscapeMaxPointLights);
		s_LandscapeUBFormat = fmt;
		s_LandscapeUB = new CUniformBuffer();
		s_LandscapeUB->Format = *fmt;
		s_LandscapeUB->UsageHint = CUniformBuffer::StreamDraw;
	}

	bool isGLSLProfile(NL3D::IProgram::TProfile profile)
	{
		return profile == NL3D::IProgram::glsl330v || profile == NL3D::IProgram::glsl330f
			|| profile == NL3D::IProgram::glsl300esv || profile == NL3D::IProgram::glsl300esf;
	}

	const char *programProfileName(NL3D::IProgram::TProfile profile)
	{
		switch (profile)
		{
		case NL3D::IProgram::nelvp: return "nelvp";
		case NL3D::IProgram::glsl330v: return "glsl330v";
		case NL3D::IProgram::glsl330f: return "glsl330f";
		case NL3D::IProgram::glsl300esv: return "glsl300esv";
		case NL3D::IProgram::glsl300esf: return "glsl300esf";
		case NL3D::IProgram::arbfp1: return "arbfp1";
		case NL3D::IProgram::arbvp1: return "arbvp1";
		default: return "?";
		}
	}

	// Per-profile GLSL prefixes: #version + attribute/varying declarations.
	// The driver (insertBuiltinHeaders) injects the builtin (NlModel/NlCamera/
	// NlLightTable) and user (NlDynLandscape) uniform blocks after the leading
	// #version/#extension/precision lines of these prefixes. The glsl300es
	// (linked) variant must not use layout() on varyings (GLSL ES 3.00
	// forbids it — the GL linker matches VP outputs to PP inputs by name);
	// the SSO glsl330 variant pins locations per the VaryingLocation* contract
	// (ecPos=0, texCoord0..2=8..10). Attribute locations follow the GL3
	// vertex buffer binding map (position=0, normal=2, Empty[alias Tangent]=7
	// — CVertexBuffer::Empty is a deprecated alias of Tangent, enum 15, NOT
	// the PaletteSkin slot at GL index 6; the legacy vp1 assembly's v[7].x is
	// exactly the Tangent GL index).
	const char *GLSLVPPrefixSSO =
		"#version 330\n"
		"#extension GL_ARB_separate_shader_objects : enable\n"
		"\n"
		"out gl_PerVertex { vec4 gl_Position; };\n"
		"\n"
		"layout(location = 0) in vec4 position;\n"
		"layout(location = 2) in vec4 normal;\n"
		// CVertexBuffer::Empty is a DEPRECATED ALIAS of Tangent (enum 15) —
		// the region VB per-vertex alpha therefore travels the Tangent slot,
		// GLVertexAttribIndex[Tangent] = 7 (= the legacy vp1 assembly's v[7]).
		"layout(location = 7) in vec4 empty;\n"
		"\n"
		"layout(location = 0) smooth out vec4 ecPos;\n"
		"layout(location = 8) smooth out vec4 texCoord0;\n"
		"layout(location = 9) smooth out vec4 texCoord1;\n"
		"layout(location = 10) smooth out vec4 texCoord2;\n"
		"\n";

	const char *GLSLVPPrefix300es =
		"#version 300 es\n"
		"precision highp float;\n"
		"precision highp int;\n"
		"\n"
		"layout(location = 0) in vec4 position;\n"
		"layout(location = 2) in vec4 normal;\n"
		// CVertexBuffer::Empty is a DEPRECATED ALIAS of Tangent (enum 15) —
		// the region VB per-vertex alpha therefore travels the Tangent slot,
		// GLVertexAttribIndex[Tangent] = 7 (= the legacy vp1 assembly's v[7]).
		"layout(location = 7) in vec4 empty;\n"
		"\n"
		"smooth out vec4 ecPos;\n"
		"smooth out vec4 texCoord0;\n"
		"smooth out vec4 texCoord1;\n"
		"smooth out vec4 texCoord2;\n"
		"\n";

	const char *GLSLFPPrefixSSO =
		"#version 330\n"
		"#extension GL_ARB_separate_shader_objects : enable\n"
		"\n"
		"layout(location = 0) smooth in vec4 ecPos;\n"
		"layout(location = 8) smooth in vec4 texCoord0;\n"
		"layout(location = 9) smooth in vec4 texCoord1;\n"
		"layout(location = 10) smooth in vec4 texCoord2;\n"
		"out vec4 fragColor;\n"
		// Sampler uniforms named after CProgramIndex::Sampler0/1/2 so
		// setupInitialUniforms binds material texture units 0/1/2 to them.
		"uniform sampler2D sampler0;\n"
		"uniform sampler2D sampler1;\n"
		"uniform sampler2D sampler2;\n"
		"\n";

	const char *GLSLFPPrefix300es =
		"#version 300 es\n"
		"precision highp float;\n"
		"precision highp int;\n"
		"\n"
		"smooth in vec4 ecPos;\n"
		"smooth in vec4 texCoord0;\n"
		"smooth in vec4 texCoord1;\n"
		"smooth in vec4 texCoord2;\n"
		"out vec4 fragColor;\n"
		// Sampler uniforms named after CProgramIndex::Sampler0/1/2 so
		// setupInitialUniforms binds material texture units 0/1/2 to them.
		"uniform sampler2D sampler0;\n"
		"uniform sampler2D sampler1;\n"
		"uniform sampler2D sampler2;\n"
		"\n";
}

/*class CVertexProgramDynLandscape : public CVertexProgram
{
public:
	struct CIdx
	{
		// 0-3 mvp
		//uint WorldToUV0; // 4
		//uint WorldToUV1; // 5
		//uint RefCamDist; // 6
		//uint DistScaleBias; // 7
		//uint Diffuse; // 8
		//// 9
		//// 10
		//uint BlendScale; // 11
	};
	CVertexProgramDynLandscape()
	{
		CIFile file(DynLandscapeProgramName + DynLandscapeVertexProgramExt, true);
		file.serial(m_source);

		// nelvp
		{
			CSource *source = new CSource();
			source->Profile = nelvp;
			source->DisplayName = "nelvp/";
			source->DisplayName += DynLandscapeProgramName;
			source->setSourcePtr(m_source.c_str());
			source->ParamIndices["modelViewProjection"] = 0;
			//source->ParamIndices["worldToUV0"] = 4;
			//source->ParamIndices["worldToUV1"] = 5;
			//source->ParamIndices["refCamDist"] = 6;
			//source->ParamIndices["distScaleBias"] = 7;
			//source->ParamIndices["diffuse"] = 8;
			//source->ParamIndices["blendScale"] = 11;
			addSource(source);
		}
		// TODO_VP_GLSL
	}
	~CVertexProgramDynLandscape()
	{

	}
	virtual void buildInfo()
	{
		CVertexProgram::buildInfo();
		//m_Idx.WorldToUV0 = getUniformIndex("worldToUV0");
		//nlassert(m_Idx.WorldToUV0 != ~0);
		//m_Idx.WorldToUV1 = getUniformIndex("worldToUV1");
		//nlassert(m_Idx.WorldToUV1 != ~0);
		//m_Idx.RefCamDist = getUniformIndex("refCamDist");
		//nlassert(m_Idx.RefCamDist != ~0);
		//m_Idx.DistScaleBias = getUniformIndex("distScaleBias");
		//nlassert(m_Idx.DistScaleBias != ~0);
		//m_Idx.Diffuse = getUniformIndex("diffuse");
		//nlassert(m_Idx.Diffuse != ~0);
		//m_Idx.BlendScale = getUniformIndex("blendScale");
		//nlassert(m_Idx.BlendScale != ~0);
	}
	inline const CIdx &idx() const { return m_Idx; }

private:
	CIdx m_Idx;
	std::string m_source;
};


class CPixelProgramDynLandscape : public CPixelProgram
{

};*/

CDynLandscape::CDynLandscape()
{
	m_VP = NULL;
	m_PP = NULL;
	m_glslVPActive = false;
	m_glslPPActive = false;
	m_vegetMergedAtlasInstalled = false;

	readShaderFiles();

	m_Mat.initUnlit();
	m_Mat.setBlend(true);
	m_Mat.setBlendFunc(CMaterial::srcalpha, CMaterial::invsrcalpha);
}

CDynLandscape::~CDynLandscape()
{
	// Last chance for the minimap tile store: the queued tile images are only
	// in memory until their worker-pool write completes, so a normal quit (or a
	// handled fatal error) must wait for them here, while the worker pool is
	// still alive. A hard kill or crash cannot be caught; it loses only the
	// captures still queued (a few seconds at most since the write queue
	// drains), and those tiles re-capture from the reveal when the player
	// comes back.
	dynMinimapCapture().flushStoreWrites();

	// Must run before the base destructor destroys _VegetableManager.
	clearVegetableBlocks();
	clearVegetSideBanks();
}

namespace
{
	// Reads a shader source file from the search paths. Non-throwing: returns
	// false (and leaves dest empty) when the file is missing so optional files
	// (the GLSL bodies) may be absent — the assembly fallbacks still load.
	bool readProgramFile(const std::string &name, std::string &dest)
	{
		dest.clear();
		std::string path = CPath::lookup(name, false, false, true);
		if (path.empty())
		{
			nlwarning("3D: dynlandscape: shader file '%s' not found on search paths", name.c_str());
			return false;
		}
		CIFile file(path, true);
		uint fileSize = file.getFileSize();
		dest.resize(fileSize);
		file.serialBuffer((uint8*)dest.data(), fileSize);
		return true;
	}
}

void CDynLandscape::readShaderFiles()
{
	// Any of these may fail to load if the search paths miss the file;
	// setupPrograms() compiles only the sources that are actually present.
	readProgramFile(std::string(DynLandscapeProgramName) + DynLandscapeVertexProgramExt, m_VPSource);
	readProgramFile(std::string(DynLandscapeProgramName) + DynLandscapeFragmentProgramExt, m_PPSource);
	readProgramFile(DynLandscapeVertexGLSLFile, m_VPGLSLBody);
	readProgramFile(DynLandscapeFragmentGLSLFile, m_PPGLSLBody);
}

void CDynLandscape::clear()
{
	clearVegetableBlocks();
	clearVegetSideBanks();
	clearGeneratedMeshes();
	clearDiffusePatchAtlasTextures();
	CLandscape::clear();
}

void CDynLandscape::clearGeneratedMeshes()
{
	// Blocks reference mesh-owned placement data: drop them with the meshes.
	clearVegetableBlocks();
	for (uint i = 0; i < LOD_COUNT; ++i)
	{
		m_regionsList[i].clear();
	}
	// The map store is tied to these meshes: drop the in-memory tiles (their
	// textures reference the old meshes) and let the next pump re-adopt the
	// images kept on disk. Tiles covered by the new meshes are marked dirty as
	// they are generated, so the map follows the new terrain.
	dynMinimapCapture().invalidateAll();
}

// ****************************************************************************
void CDynLandscape::setDynamicPointLights(const std::vector<CPointLight*>& lights, const CVector& viewCenter)
{
	if (!s_LandscapeUB)
		return;

	// Build a conservative world-space extent from terrain that can be rendered
	// this frame. Region bounds are local to their sector; use the exact same
	// translation and scale as renderRegions/renderTransitions.
	bool hasTerrainBounds = false;
	CVector terrainMin;
	CVector terrainMax;
	auto includeMesh = [&](uint lod, TGenericSectorId sectorId, CRegionMesh* mesh)
	{
		if (mesh == nullptr || mesh->m_submeshes.empty())
			return;

		CVectorI sectorPos;
		CSectorLod::idToPos(lod, sectorId, sectorPos);
		const float scale = CSectorLod::getVoxelSize(lod) * pow(2.f, (float)lod);
		const float sideSize = CSectorLod::getSideSize(lod);
		CMatrix transform;
		transform.identity();
		transform.translate(CVector(sectorPos.x * sideSize, sectorPos.y * sideSize, sectorPos.z * sideSize));
		transform.setScale(scale);
		const CAABBox worldBounds = CAABBox::transformAABBox(transform, mesh->m_bv);
		const CVector boundsMin = worldBounds.getMin();
		const CVector boundsMax = worldBounds.getMax();
		if (!hasTerrainBounds)
		{
			terrainMin = boundsMin;
			terrainMax = boundsMax;
			hasTerrainBounds = true;
		}
		else
		{
			terrainMin.x = std::min(terrainMin.x, boundsMin.x);
			terrainMin.y = std::min(terrainMin.y, boundsMin.y);
			terrainMin.z = std::min(terrainMin.z, boundsMin.z);
			terrainMax.x = std::max(terrainMax.x, boundsMax.x);
			terrainMax.y = std::max(terrainMax.y, boundsMax.y);
			terrainMax.z = std::max(terrainMax.z, boundsMax.z);
		}
	};

	for (uint lod = 0; lod < LOD_COUNT; ++lod)
	{
		for (const auto& entry : m_regionsList[lod])
		{
			CRegionMesh* mesh = static_cast<CRegionMesh*>(entry.second.getPtr());
			if (mesh != nullptr && mesh->m_displayFactor >= 1.f)
				includeMesh(lod, entry.first, mesh);
		}
	}
	for (const auto& transitionPtr : m_transitionsList)
	{
		CSectorTransition* transition = transitionPtr.getPtr();
		if (transition == nullptr)
			continue;
		if (transition->m_previousFactor < 1.f)
		{
			for (uint i = 0; i < transition->m_previousMeshes.size(); ++i)
				includeMesh(transition->m_previousLod, transition->m_previousSectorIds[i],
					static_cast<CRegionMesh*>(transition->m_previousMeshes[i].getPtr()));
		}
		else if (transition->m_nextFactor < 1.f)
		{
			for (uint i = 0; i < transition->m_nextMeshes.size(); ++i)
				includeMesh(transition->m_nextLod, transition->m_nextSectorIds[i],
					static_cast<CRegionMesh*>(transition->m_nextMeshes[i].getPtr()));
		}
	}

	struct CLightCandidate
	{
		CPointLight* Light;
		float ViewDistanceSquared;
	};
	std::vector<CLightCandidate> candidates;
	if (hasTerrainBounds)
	{
		for (CPointLight* light : lights)
		{
			// Ambient IG lights are not dynamic point-light sources for terrain.
			if (light == nullptr || light->getType() != CPointLight::PointLight)
				continue;

			const CVector& position = light->getPosition();
			// Match CLightingManager's finite query radius for lights with
			// attenuation disabled. Attenuated lights use their declared range.
			const float range = light->getAttenuationEnd() > 0.f ? light->getAttenuationEnd() : 1000.f;
			const float dx = std::max(std::max(terrainMin.x - position.x, 0.f), position.x - terrainMax.x);
			const float dy = std::max(std::max(terrainMin.y - position.y, 0.f), position.y - terrainMax.y);
			const float dz = std::max(std::max(terrainMin.z - position.z, 0.f), position.z - terrainMax.z);
			if (dx * dx + dy * dy + dz * dz > range * range)
				continue;

			candidates.push_back({ light, (position - viewCenter).sqrnorm() });
		}
	}

	// Keep the lights nearest the active view first. In particular, the
	// player's worn lamp is local to the view and must not be crowded out by
	// unrelated background lights when the bounded array overflows.
	std::sort(candidates.begin(), candidates.end(), [](const CLightCandidate& a, const CLightCandidate& b)
	{
		return a.ViewDistanceSquared < b.ViewDistanceSquared;
	});
	const uint count = (uint)std::min(candidates.size(), (size_t)DynLandscapeMaxPointLights);

	s_LandscapeUB->lock();
	s_LandscapeUB->set(s_LandscapeUBOOffsets.LightingParams, (float)count, 0.f, 0.f, 0.f);
	for (uint i = 0; i < count; ++i)
	{
		CLight driverLight;
		candidates[i].Light->setupDriverLightRaw(driverLight);
		const CVector& position = driverLight.getPosition();
		const CRGBA diffuse = driverLight.getDiffuse();
		const sint lightOffset = s_LandscapeUBOOffsets.PointLights + (sint)i * DynLandscapePointLightStride;
		const float invColorScale = 1.f / 255.f;
		s_LandscapeUB->set(lightOffset,
			position.x, position.y, position.z,
			candidates[i].Light->getAttenuationEnd() > 0.f ? candidates[i].Light->getAttenuationEnd() : 1000.f);
		s_LandscapeUB->set(lightOffset + 16,
			diffuse.R * invColorScale, diffuse.G * invColorScale, diffuse.B * invColorScale,
			candidates[i].Light->getAttenuationBegin());
		s_LandscapeUB->set(lightOffset + 32,
			driverLight.getConstantAttenuation(), driverLight.getLinearAttenuation(),
			driverLight.getQuadraticAttenuation(), 0.f);
	}
	s_LandscapeUB->unlock();
}

// ****************************************************************************
// Per-biome vegetable banks.
//
// Every biome resolves its vegetable descs from its OWN ecosystem tile bank,
// declared in the environment cfg (VegetBank) — jungle included, whose bank
// is the same file the main TileBank was serialised from (the dyn continent
// reuses the newbieland sheet). A (biome, material) surface group resolves by
// the same name-prefix tile match as CMaterialTextureSet::bindSet; textures
// are never loaded from these banks (the main TileBank stays the only texture
// source), so a material whose tile binding lives only in another ecosystem's
// bank still binds its texture from the main bank and its vegetable desc from
// here.
namespace
{
	// Season postfix inserted into a file name before its extension.
	std::string vegetPostfixedName(const std::string& name, const std::string& postfix)
	{
		std::string::size_type pos = name.rfind('.');
		if (pos == std::string::npos)
			return name + postfix;
		return name.substr(0, pos) + postfix + name.substr(pos);
	}
}

void CDynLandscape::clearVegetSideBanks()
{
	for (auto& kv : m_vegetSideBanks)
		delete kv.second;
	m_vegetSideBanks.clear();
}

namespace
{
	std::string transitionAlphaSetName(const std::string& alphaName)
	{
		std::string fileName = alphaName;
		const size_t separator = fileName.find_last_of("/\\");
		if (separator != std::string::npos)
			fileName.erase(0, separator + 1);
		for (char& c : fileName)
			c = (char)tolower((unsigned char)c);

		const std::string prefix = "alpha_noise";
		const size_t marker = fileName.find(prefix);
		if (marker == std::string::npos)
			return std::string();

		const size_t setPos = marker + prefix.size();
		if (setPos >= fileName.size())
			return std::string();
		if (fileName[setPos] >= 'b' && fileName[setPos] <= 'd')
			return std::string(1, (char)toupper((unsigned char)fileName[setPos]));
		if (fileName[setPos] == 'a')
			return "A";
		if (fileName[setPos] == '_')
		{
			if (setPos + 1 < fileName.size() && fileName[setPos + 1] >= 'a' && fileName[setPos + 1] <= 'd'
				&& setPos + 2 < fileName.size() && fileName[setPos + 2] == '_')
				return std::string(1, (char)toupper((unsigned char)fileName[setPos + 1]));
			return "A";
		}
		return std::string();
	}

	std::string transitionMaskFileName(const CMaterialTextureDef& textDef,
		const std::string& seasonPostfix)
	{
		if (textDef.m_alphaSetName.empty())
			return std::string();

		std::string season = seasonPostfix;
		for (char& c : season)
			c = (char)tolower((unsigned char)c);
		if (!season.empty() && season[0] == '_')
			season.erase(0, 1);

		char id[3];
		snprintf(id, sizeof(id), "%02u", (uint)textDef.m_alphaMaskId);
		const char setLetter = (char)tolower((unsigned char)textDef.m_alphaSetName[0]);
		if (setLetter < 'a' || setLetter > 'd')
			return std::string();

		std::string fileName = "alpha_noise";
		if (setLetter != 'a')
			fileName += setLetter;
		fileName += "_";
		fileName += id;
		if (!season.empty())
			fileName += "_" + season;
		return fileName + ".dds";
	}
}

void CDynLandscape::bindTransitionMetadata(NL3D::CTileBank& tileBank)
{
	CMaterialLibrary& library = CMaterialLibrary::instance();
	for (uint materialId = 0; materialId <= library.getMaxMaterialId(); ++materialId)
	{
		CMaterialDefinition* material = library.getMaterialDef(materialId);
		if (material == nullptr)
			continue;
		for (uint biomeId = 0; biomeId <= library.getMaxEnvironmentId(); ++biomeId)
		{
			CMaterialTextureSet* textureSet = material->getTextureSet(biomeId);
			if (textureSet == nullptr)
				continue;

			auto bindDefinitions = [&tileBank](std::vector<CMaterialTextureDef>& definitions)
			{
				for (CMaterialTextureDef& definition : definitions)
				{
					definition.m_tileSetIndex = -1;
					definition.m_tileSetName.clear();
					definition.m_alphaSetName.clear();
					definition.m_displacementMapIndices.clear();
					definition.m_displacementMapNames.clear();
					if (definition.m_variations.empty())
						continue;

					int tileSetIndex = -1;
					int tileNumber = -1;
					CTileBank::TTileType tileType = CTileBank::undefined;
					tileBank.getTileXRef(definition.m_variations[0], tileSetIndex, tileNumber, tileType);
					if (tileSetIndex < 0 || tileSetIndex >= tileBank.getTileSetCount())
						continue;

					definition.m_tileSetIndex = tileSetIndex;
					const CTileSet* tileSet = tileBank.getTileSet(tileSetIndex);
					definition.m_tileSetName = tileSet->getName();
					for (sint transition = 0; transition < CTileSet::count; ++transition)
					{
						const CTileSetTransition* transitionTile = tileSet->getTransition(transition);
						if (transitionTile == nullptr)
							continue;
						const sint32 alphaTileIndex = transitionTile->getTile();
						if (alphaTileIndex < 0 || alphaTileIndex >= tileBank.getTileCount())
							continue;
						const CTile* alphaTile = tileBank.getTile(alphaTileIndex);
						definition.m_alphaSetName = transitionAlphaSetName(
							alphaTile->getRelativeFileName(CTile::alpha));
						if (!definition.m_alphaSetName.empty())
							break;
					}

					for (uint displacement = CTileSet::FirstDisplace; displacement <= CTileSet::LastDisplace; ++displacement)
					{
						const uint32 mapIndex = tileSet->getDisplacementTile((CTileSet::TDisplacement)displacement);
						if (mapIndex >= tileBank.getDisplacementMapCount())
							continue;
						const char* mapName = tileBank.getDisplacementMap(mapIndex);
						if (mapName == nullptr || mapName[0] == '\0'
							|| std::find(definition.m_displacementMapIndices.begin(), definition.m_displacementMapIndices.end(), mapIndex)
								!= definition.m_displacementMapIndices.end())
							continue;
						definition.m_displacementMapIndices.push_back(mapIndex);
						definition.m_displacementMapNames.push_back(mapName);
					}
				}
			};

			bindDefinitions(textureSet->m_textures);
			bindDefinitions(textureSet->m_texturesSides);
			bindDefinitions(textureSet->m_texturesTop);
		}
	}
}

std::string CDynLandscape::resolveTransitionMaskPath(const CMaterialTextureDef& textDef) const
{
	std::string fileName = transitionMaskFileName(textDef, m_transitionSeasonPostfix);
	if (fileName.empty())
		return std::string();

	std::string resolved = NLMISC::CPath::lookup(fileName, false, false);
	if (resolved.empty() && !m_transitionSeasonPostfix.empty())
	{
		fileName = transitionMaskFileName(textDef, std::string());
		resolved = NLMISC::CPath::lookup(fileName, false, false);
	}
	return resolved.empty() ? std::string() : resolved;
}

void CDynLandscape::applyVegetSeasonPostfix(NL3D::CTileBank* sideBank)
{
	if (sideBank == nullptr || m_vegetSeasonPostfix.empty())
		return;

	// Same treatment as the main bank (postfixTileVegetableDesc, applied by
	// the continent selection before flushTiles), per tileset and only when
	// the postfixed .vegetset resolves on the search paths: the ecosystems
	// ship season variants for some tilesets only, and loadTileVegetableDesc
	// yields an empty desc on a missing file — which would silently unplant
	// the tileset.
	const uint tileSetCount = (uint)sideBank->getTileSetCount();
	for (uint ts = 0; ts < tileSetCount; ++ts)
	{
		CTileSet* tileSet = sideBank->getTileSet((sint)ts);
		if (tileSet == nullptr)
			continue;
		const std::string& baseName = tileSet->getTileVegetableDescFileName();
		if (baseName.empty())
			continue;
		const std::string postfixed = vegetPostfixedName(baseName, m_vegetSeasonPostfix);
		if (!CPath::lookup(postfixed, false, false).empty())
			tileSet->setTileVegetableDescFileName(postfixed);
	}
}

void CDynLandscape::loadVegetSideBanks()
{
	if (!m_vegetSideBanks.empty())
	{
		// Stale desc pointers would dangle: drop the blocks with the banks.
		nlwarning("3D: dynlandscape: vegetable banks reloaded — releasing %u vegetable blocks", (uint)m_vegetableBlocks.size());
		clearVegetableBlocks();
		clearVegetSideBanks();
	}

	CMaterialLibrary& materialLibrary = CMaterialLibrary::instance();
	for (uint envId = 0; envId <= materialLibrary.getMaxEnvironmentId(); ++envId)
	{
		const CEnvironmentDefinition* envDef = materialLibrary.getEnvironmentDef(envId);
		if (envDef == nullptr)
			continue;

		const char* bankFile = envDef->getVegetBankFile();
		if (bankFile == nullptr || bankFile[0] == '\0')
			continue;

		const std::string path = CPath::lookup(bankFile, false, false, true);
		if (path.empty())
		{
			nlwarning("3D: dynlandscape: vegetable bank '%s' (biome %u, %s) not found on search paths — this biome stays vegetation-free",
				bankFile, envId, envDef->getName());
			continue;
		}

		CTileBank* sideBank = new CTileBank;
		try
		{
			CIFile bankStream(path);
			sideBank->serial(bankStream);
			// Same normalization as loadBankFiles (tile filenames are matched
			// by name prefix only, as in CMaterialTextureSet::bindSet).
			sideBank->makeAllPathRelative();
			sideBank->makeAllExtensionDDS();
			sideBank->setAbsPath("");
			applyVegetSeasonPostfix(sideBank);
			sideBank->loadTileVegetableDescs();
			sideBank->initTileVegetableDescs(_VegetableManager);
			m_vegetSideBanks[envId] = sideBank;
			nlinfo("3D: dynlandscape: vegetable bank '%s' loaded for biome %u (%s): %u tilesets",
				bankFile, envId, envDef->getName(), (uint)sideBank->getTileSetCount());
		}
		catch (const Exception& e)
		{
			nlwarning("3D: dynlandscape: failed to load vegetable bank '%s': %s", bankFile, e.what());
			delete sideBank;
		}
	}
}

// ****************************************************************************
// Microvegetation blocks. See CDynVegetableBlock in
// dyn_landscape.h; the ring-band logic mirrors stock
// CLandscapeVegetableBlock::update (landscape_vegetable_block.cpp).

// Per-frame budget of vegetable IG commits (initial plantings and ring band
// changes; each IG creation counts 1). Tuned via "dyn_vegetbudget".
uint g_maxVegetCommit = 256;

namespace
{
	// Distances type squared (stock CLVBSqrDistLUT: (i*ELTDIST)^2).
	struct CDynVBSqrDistLUT
	{
		float Array[NL3D_VEGETABLE_BLOCK_NUMDIST + 1];
		CDynVBSqrDistLUT()
		{
			for (uint i = 0; i < NL3D_VEGETABLE_BLOCK_NUMDIST + 1; ++i)
			{
				const float d = i * NL3D_VEGETABLE_BLOCK_ELTDIST;
				Array[i] = d * d;
			}
		}
	};
	const CDynVBSqrDistLUT DynVBSqrDistLUT;
}

// ****************************************************************************
namespace
{
	// Case-insensitive prefix match with the bindSet next-char guard: the
	// base name must extend to '-' or the end of the filename, so "f-desert"
	// does not match "f-desertalternatif" (nested base names in one bank).
	// The comparison folds ASCII case because the Roots material cfgs carry
	// lowercase base names (pr-*) while the bank tiles are uppercase (PR-*).
	bool tileNameMatchesBaseNoCase(const std::string& tileFilename, const std::string& baseName)
	{
		if (tileFilename.size() < baseName.size())
			return false;
		for (size_t i = 0; i < baseName.size(); ++i)
		{
			if (tolower((unsigned char)tileFilename[i]) != tolower((unsigned char)baseName[i]))
				return false;
		}
		const char next = baseName.size() < tileFilename.size() ? tileFilename[baseName.size()] : '\0';
		return next == '\0' || next == '-';
	}
} // namespace

// ****************************************************************************
const NL3D::CTileVegetableDesc* CDynLandscape::resolveVegetDescForGroup(Voxel::BiomeType biome, Voxel::MaterialType material,
	EVegetSurfaceCategory category) const
{
	// Biome ecosystem bank (environment cfg VegetBank — every biome resolves
	// the same way, jungle included): same name-prefix tile match as bindSet
	// (case-insensitive, next-char '\0'/'-' guard), textures in cfg order,
	// tiles in bank order; the first tileset with a non-empty desc wins (the
	// analog of bindSet's variations[0] tile -> its tileset desc).
	auto it = m_vegetSideBanks.find(biome);
	if (it == m_vegetSideBanks.end())
		return nullptr;

	const CMaterialDefinition* matDef = CMaterialLibrary::instance().getMaterialDef(material);
	if (matDef == nullptr)
		return nullptr;
	const CMaterialTextureSet* textSet = matDef->getTextureSet(biome);
	if (textSet == nullptr)
		return nullptr;

	// Texture-list scan order mirrors the renderer: steep facets draw the
	// side textures (Falaise scans m_texturesSides first), flat facets the
	// top ones (m_textures first); m_texturesTop is the last fallback.
	const std::vector<CMaterialTextureDef>* lists[3];
	if (category == EVegetSurfaceCategory::Falaise)
	{
		lists[0] = &textSet->m_texturesSides;
		lists[1] = &textSet->m_textures;
		lists[2] = &textSet->m_texturesTop;
	}
	else
	{
		lists[0] = &textSet->m_textures;
		lists[1] = &textSet->m_texturesSides;
		lists[2] = &textSet->m_texturesTop;
	}

	const CTileBank* sideBank = it->second;
	const uint tileCount = (uint)sideBank->getTileCount();
	for (uint l = 0; l < 3; ++l)
	{
		for (const CMaterialTextureDef& textureDef : *lists[l])
		{
			for (uint tileIdx = 0; tileIdx < tileCount; ++tileIdx)
			{
				const CTile* tile = sideBank->getTile((sint)tileIdx);
				if (tile == nullptr)
					continue;
				if (!tileNameMatchesBaseNoCase(tile->getRelativeFileName(CTile::diffuse), textureDef.m_baseName))
					continue;

				int tileSetId = -1, number = -1;
				CTileBank::TTileType type = CTileBank::undefined;
				sideBank->getTileXRef((int)tileIdx, tileSetId, number, type);
				// NB: getTileXRef leaves the XRef uninitialized for tiles no
				// tileset owns, and getTileSet indexes raw — bounds-check first.
				if (tileSetId < 0 || tileSetId >= sideBank->getTileSetCount())
					continue;
				const CTileSet* tileSet = sideBank->getTileSet(tileSetId);
				if (tileSet == nullptr)
					continue;

				const CTileVegetableDesc& desc = tileSet->getTileVegetableDesc();
				if (!desc.empty())
					return &desc;
			}
		}
	}
	return nullptr;
}

// ****************************************************************************
// Merged microvegetation atlas.
//
// Vegetable shapes carry Tex0 UVs of THEIR ecosystem's atlas (each
// per-ecosystem atlas is an independent 512x512 texture: jungle, fyros,
// tryker, prime roots). The vegetable manager binds ONE stage-1 texture for
// the whole render pass, so a dyn session — which plants all ecosystems at
// once — needs a single texture holding all of them:
// CMicroVegetDynAtlasTexture composes the four ecosystem atlases into one
// 2x2 (1024x1024) texture at generate time, and
// CDynLandscape::ensureVegetShapeAtlasRemap scales each shape's Tex0 into
// its ecosystem's quarter at first use (before the first IG compile copies
// Tex0 into the vegetable VBs). The composite uses the season-postfixed
// source variants of the requested season (per-quarter BASE fallback) and
// is reinstalled on every complete continent re-select with the new
// season; the quarter layout is season-independent, so shape UV remaps
// stay valid across season changes.
namespace
{
	// The merged-atlas grid is 2x2; the environment cfgs declare which
	// quarter each ecosystem atlas occupies (VegetAtlasQuarter).
	const uint DynVegetQuarterCount = 4;

	// Quarter min UV, from the quarter index (0=top-left, 1=top-right,
	// 2=bottom-left, 3=bottom-right). v axis: the GL3 driver uploads bitmap
	// rows without a vertical flip, so v=0 is the first stored row for both
	// the composed texture and the remap (the quarters are composed in raw
	// row order, matching the source DDS row order).
	CUV dynVegetQuarterMinUV(uint quarter)
	{
		return CUV((quarter % 2) ? 0.5f : 0.f, (quarter / 2) ? 0.5f : 0.f);
	}

	// Quarter -> base atlas file name, collected from the environment cfgs
	// (VegetAtlas/VegetAtlasQuarter) and cached: the layout must stay stable
	// for the whole session (shape UV remaps are keyed by quarter). Two
	// environments may share a quarter (forest and jungle both use the
	// jungle atlas); the first declaration in environment-id order wins.
	std::map<uint, std::string> dynVegetAtlasSources()
	{
		static std::map<uint, std::string> sources;
		static bool initialized = false;
		if (!initialized)
		{
			initialized = true;
			CMaterialLibrary& materialLibrary = CMaterialLibrary::instance();
			for (uint envId = 0; envId <= materialLibrary.getMaxEnvironmentId(); ++envId)
			{
				const CEnvironmentDefinition* envDef = materialLibrary.getEnvironmentDef(envId);
				if (envDef == nullptr || envDef->getVegetAtlasName()[0] == '\0')
					continue;
				const sint quarter = envDef->getVegetAtlasQuarter();
				if (quarter < 0 || (uint)quarter >= DynVegetQuarterCount)
				{
					nlwarning("3D: dynlandscape: environment %u (%s) declares atlas quarter %d outside the 2x2 grid — atlas ignored",
						envId, envDef->getName(), (int)quarter);
					continue;
				}
				sources.emplace((uint)quarter, envDef->getVegetAtlasName());
			}
		}
		return sources;
	}

	// Biome id (environment cfg id) -> quarter index; 0xFF = no atlas
	// declared for that biome.
	uint8 dynVegetBiomeToQuarter(Voxel::BiomeType biome)
	{
		const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(biome);
		if (envDef == nullptr || envDef->getVegetAtlasName()[0] == '\0' || envDef->getVegetAtlasQuarter() < 0)
			return 0xFF;
		return (uint8)envDef->getVegetAtlasQuarter();
	}

	// Season file postfixes (same convention as CSeasonFileExt::_Sp/_Su/_Au/
	// _Wi; kept local so dyn_landscape does not depend on game_share).
	// season >= 4 (Invalid) -> base, no postfix.
	const char* dynVegetSeasonExt(uint8 season)
	{
		static const char* exts[4] = { "_Sp", "_Su", "_Au", "_Wi" };
		if (season >= 4)
			return "";
		return exts[season];
	}

	// Source name with the season postfix inserted before the extension.
	std::string dynVegetSeasonSource(uint8 season, const std::string& baseName)
	{
		std::string name(baseName);
		std::string::size_type pos = name.rfind(".dds");
		if (pos != std::string::npos)
			name = name.substr(0, pos);
		return name + dynVegetSeasonExt(season) + ".dds";
	}

	// 2x2 composition of the per-ecosystem microveget atlases. Sources are
	// resolved through CPath (BNP or loose, deployment-dependent); the
	// season-postfixed variants are used when present (per-quarter fallback
	// to BASE). The quarter layout is season-independent, so shape UV
	// remaps stay valid across season changes (docs/DynMicroVegetation.md).
	class CMicroVegetDynAtlasTexture : public ITexture
	{
	public:
		NLMISC_DECLARE_CLASS(CMicroVegetDynAtlasTexture);
		// default ctor required by NLMISC_DECLARE_CLASS's creator()
		CMicroVegetDynAtlasTexture() : _Season(0xFF) {}
		CMicroVegetDynAtlasTexture(uint8 season) : _Season(season)
		{
			// Same setup as CVegetableManager::loadTexture(const string&).
			setFilterMode(ITexture::Linear, ITexture::LinearMipMapLinear);
			setWrapS(ITexture::Clamp);
			setWrapT(ITexture::Clamp);
		}

	private:
		uint8 _Season;

	public:
		virtual void doGenerate(bool async) override
		{
			CBitmap merged;
			for (const auto& source : dynVegetAtlasSources())
			{
				const uint quarter = source.first;
				const std::string& baseName = source.second;
				const std::string seasonName = dynVegetSeasonSource(_Season, baseName);
				std::string sourcePath = CPath::lookup(seasonName, false, false);
				if (sourcePath.empty() && _Season < 4)
				{
					// Seasonal variant missing for this quarter: fall back
					// to BASE (deployments shipping only the non-seasonal
					// atlas still render, uncolored).
					sourcePath = CPath::lookup(baseName, false, false);
					if (!sourcePath.empty())
						nlwarning("3D: dynlandscape: microveget atlas seasonal variant '%s' not found, using base '%s' (quarter %u)",
							seasonName.c_str(), baseName.c_str(), quarter);
				}
				if (sourcePath.empty())
				{
					nlwarning("3D: dynlandscape: microveget atlas source '%s' not found (quarter %u stays empty)",
							seasonName.c_str(), quarter);
					continue;
				}

				CBitmap sourceBitmap;
				CIFile file(sourcePath);
				if (!sourceBitmap.load(file) || sourceBitmap.getWidth() == 0)
				{
					nlwarning("3D: dynlandscape: failed to load microveget atlas source '%s'", sourcePath.c_str());
					continue;
				}
				if (!sourceBitmap.convertToType(CBitmap::RGBA))
				{
					nlwarning("3D: dynlandscape: failed to convert microveget atlas source '%s' to RGBA", sourcePath.c_str());
					continue;
				}
				if (merged.getWidth() == 0)
				{
					// All shipped atlases are the same size (512x512); compose
					// on first valid source and require it afterwards.
					merged.resize(sourceBitmap.getWidth() * 2, sourceBitmap.getHeight() * 2);
				}
				if (sourceBitmap.getWidth() * 2 != merged.getWidth() || sourceBitmap.getHeight() * 2 != merged.getHeight())
				{
					nlwarning("3D: dynlandscape: microveget atlas source '%s' size %ux%u mismatch (expected %ux%u)",
						sourcePath.c_str(), sourceBitmap.getWidth(), sourceBitmap.getHeight(),
						merged.getWidth() / 2, merged.getHeight() / 2);
					continue;
				}
				// blit() copies raw stored rows (mip 0) — orientation matches
				// dynVegetQuarterMinUV (v=0 = first stored row).
				merged.blit(&sourceBitmap, (quarter % 2) ? sourceBitmap.getWidth() : 0, (quarter / 2) ? sourceBitmap.getHeight() : 0);

			}
			if (merged.getWidth() == 0)
			{
				// Only reachable if every source failed after the precheck in
				// loadDynVegetableAtlas: opaque-black 1x1 fallback.
				merged.resize(1, 1);
				memset(&merged.getPixels(0)[0], 0, 4);
				merged.getPixels(0)[3] = 255;
			}
			merged.buildMipMaps();

			swap(merged);
		}
	};

	// Composed 2x2 atlas of four 128px diffuse variants (256x256 RGBA). Sources
	// are already season-postfixed by the tile bank and resolved through CPath
	// at generate time (driver upload), like CTextureFile. Missing sources
	// fall back to the first valid quadrant, so a family with fewer than four
	// 128px variants still composes a valid atlas.
	class CDynDiffusePatchAtlasTexture : public ITexture
	{
	public:
		NLMISC_DECLARE_CLASS(CDynDiffusePatchAtlasTexture);
		CDynDiffusePatchAtlasTexture() {}
		explicit CDynDiffusePatchAtlasTexture(const std::vector<std::string>& sourceNames)
			: _SourceNames(sourceNames)
		{
			setFilterMode(ITexture::Linear, ITexture::LinearMipMapLinear);
			setWrapS(ITexture::Repeat);
			setWrapT(ITexture::Repeat);
		}

	private:
		std::vector<std::string> _SourceNames;

	public:
		virtual void doGenerate(bool async) override
		{
			(void)async;
			CBitmap cells[4];
			bool loaded[4] = { false, false, false, false };
			uint cellWidth = 0;
			uint cellHeight = 0;
			int firstLoaded = -1;
			const uint sourceCount = std::min<uint>((uint)_SourceNames.size(), 4u);
			for (uint q = 0; q < sourceCount; ++q)
			{
				if (_SourceNames[q].empty())
					continue;
				const std::string sourcePath = CPath::lookup(_SourceNames[q], false, false);
				if (sourcePath.empty())
				{
					nlwarning("3D: dynlandscape: diffuse patch atlas source '%s' not found (quadrant %u)",
						_SourceNames[q].c_str(), q);
					continue;
				}
				CIFile file(sourcePath);
				if (!cells[q].load(file) || cells[q].getWidth() == 0)
				{
					nlwarning("3D: dynlandscape: failed to load diffuse patch atlas source '%s'", sourcePath.c_str());
					continue;
				}
				if (!cells[q].convertToType(CBitmap::RGBA))
				{
					nlwarning("3D: dynlandscape: failed to convert diffuse patch atlas source '%s' to RGBA", sourcePath.c_str());
					continue;
				}
				if (firstLoaded < 0)
				{
					firstLoaded = (int)q;
					cellWidth = cells[q].getWidth();
					cellHeight = cells[q].getHeight();
				}
				else if (cells[q].getWidth() != cellWidth || cells[q].getHeight() != cellHeight)
				{
					nlwarning("3D: dynlandscape: diffuse patch atlas source '%s' size %ux%u mismatch (expected %ux%u)",
						sourcePath.c_str(), cells[q].getWidth(), cells[q].getHeight(), cellWidth, cellHeight);
					continue;
				}
				loaded[q] = true;
			}

			CBitmap merged;
			if (firstLoaded < 0)
			{
				merged.resize(1, 1);
				memset(&merged.getPixels(0)[0], 0, 4);
				merged.getPixels(0)[3] = 255;
			}
			else
			{
				merged.resize(cellWidth * 2, cellHeight * 2);
				for (uint q = 0; q < 4; ++q)
				{
					const uint source = (q < sourceCount && loaded[q]) ? q : (uint)firstLoaded;
					merged.blit(&cells[source], (q % 2) * cellWidth, (q / 2) * cellHeight);
				}
			}
			merged.buildMipMaps();

			swap(merged);
		}
	};
}

// ****************************************************************************
NL3D::ITexture* CDynLandscape::findDiffusePatchAtlasTexture(const std::vector<std::string>& sourceNames)
{
	if (sourceNames.empty())
		return nullptr;
	std::string key;
	for (const std::string& name : sourceNames)
	{
		key += name;
		key += '\n';
	}
	auto it = m_diffusePatchAtlases.find(key);
	if (it != m_diffusePatchAtlases.end())
		return it->second;
	ITexture* texture = new CDynDiffusePatchAtlasTexture(sourceNames);
	texture->setTextureCategory(_TextureTileCategory);
	m_diffusePatchAtlases[key] = texture;
	return texture;
}

void CDynLandscape::clearDiffusePatchAtlasTextures()
{
	m_diffusePatchAtlases.clear();
}

// ****************************************************************************
bool CDynLandscape::loadDynVegetableAtlas(uint8 season)
{
	if (_VegetableManager == nullptr)
		return false;

	// Precheck: every atlas source declared by the environment cfgs must
	// resolve, else the caller keeps the stock sheet-driven single-ecosystem
	// atlas. (The seasonal variants may still be missing: doGenerate falls
	// back to the base atlas per quarter.)
	const std::map<uint, std::string> sources = dynVegetAtlasSources();
	if (sources.empty())
	{
		nlwarning("3D: dynlandscape: no microveget atlas declared by the environment cfgs (VegetAtlas), keeping stock single-atlas load");
		return false;
	}
	for (const auto& source : sources)
	{
		if (CPath::lookup(source.second, false, false).empty())
		{
			nlwarning("3D: dynlandscape: microveget atlas source '%s' (quarter %u) not found, keeping stock single-atlas load",
				source.second.c_str(), source.first);
			return false;
		}
	}

	ITexture* atlas = new CMicroVegetDynAtlasTexture(season);
	_VegetableManager->loadTexture(atlas);
	m_vegetMergedAtlasInstalled = true;
	std::string quarterList;
	for (const auto& source : sources)
	{
		if (!quarterList.empty())
			quarterList += ", ";
		quarterList += NLMISC::toString("q%u=%s", source.first, source.second.c_str());
	}
	nlinfo("3D: dynlandscape: merged microveget atlas installed (%s)", quarterList.c_str());
	return true;
}

// ****************************************************************************
bool CDynLandscape::ensureVegetShapeAtlasRemap(const std::string& shapeName, Voxel::BiomeType biome) const
{
	if (_VegetableManager == nullptr)
		return false;

	// Nothing to do unless the merged 2x2 atlas is the bound texture. With
	// the stock fallback (single full-range ecosystem atlas) quarter-scaling
	// the UVs would sample a quarter-sized crop of that atlas.
	if (!m_vegetMergedAtlasInstalled)
	{
		static bool warnedNotInstalled = false;
		if (!warnedNotInstalled)
		{
			warnedNotInstalled = true;
			nlwarning("3D: dynlandscape: merged microveget atlas not installed, skipping UV remap (shapes keep their ecosystem-atlas UVs)");
		}
		return true;
	}

	const uint8 quarter = dynVegetBiomeToQuarter(biome);
	if (quarter == 0xFF)
	{
		static std::set<uint8> warnedBiomes;
		if (warnedBiomes.insert(biome).second)
			nlwarning("3D: dynlandscape: no microveget atlas quarter for biome %u (shape '%s' uses jungle UVs)", (uint)biome, shapeName.c_str());
		return false;
	}

	CVegetableShape* shape = _VegetableManager->getVegetableShape(shapeName);
	if (shape == nullptr)
		return false;

	// Remap is keyed by shape name (the manager caches shapes): do it once,
	// before the first IG of this shape compiles Tex0 into the vegetable VBs.
	auto it = m_vegetShapeAtlasQuarter.find(shapeName);
	if (it != m_vegetShapeAtlasQuarter.end())
	{
		if (it->second != quarter)
		{
			static std::set<std::string> warnedShapes;
			if (warnedShapes.insert(shapeName).second)
				nlwarning("3D: dynlandscape: shape '%s' already remapped to atlas quarter %u, ignoring quarter %u (same shape name in several ecosystems?)",
					shapeName.c_str(), (uint)it->second, (uint)quarter);
		}
		return true;
	}
	m_vegetShapeAtlasQuarter[shapeName] = quarter;

	CVertexBufferReadWrite vba;
	shape->VB.lock(vba);
	const uint numVertices = shape->VB.getNumVertices();
	const CUV quarterMin = dynVegetQuarterMinUV(quarter);
	for (uint i = 0; i < numVertices; ++i)
	{
		CUV* uv = vba.getTexCoordPointer(i, 0);
		uv->U = quarterMin.U + uv->U * 0.5f;
		uv->V = quarterMin.V + uv->V * 0.5f;
	}
	return true;
}

// ****************************************************************************
void CDynLandscape::ensureVegetShapeDistanceFade(const std::string& shapeName) const
{
	if (_VegetableManager == nullptr)
		return;

	// One-shot per shape name (the manager caches shapes by name; the record
	// must survive clear() like the atlas remap record).
	if (m_vegetShapeFadeForced.insert(shapeName).second)
	{
		CVegetableShape* shape = _VegetableManager->getVegetableShape(shapeName);
		if (shape == nullptr)
		{
			// Missing shape file: retry on the next IG creation of this name.
			m_vegetShapeFadeForced.erase(shapeName);
			return;
		}

		// Legacy ecosystems authored the .veget AlphaBlend flag inconsistently:
		// every in-use Fyros (desert) tileset carries it and fades over the
		// stock ZSort pass, while most Tryker (lakes) shore/swamp shapes do not
		// — those compile into the opaque pass and pop in/out at the 10 m band
		// edges (docs/DynMicroVegetation.md). The dyn landscape always fades
		// its microvegetation: force the flag on the manager's cached shape so
		// every instance compiles into the ZSort pass with the per-vertex
		// blend distance. The ZSort pass keeps the 0.5 alpha test, so cutout
		// edges are preserved. Only force where the stock pass model can fade
		// at all (CVegetableShape::build: 2Sided and unlit or
		// precomputed-lighting — otherwise the ZSort pass is unreachable);
		// anything else keeps the authored behavior.
		if (!shape->AlphaBlend && shape->DoubleSided && (!shape->Lighted || shape->PreComputeLighting))
		{
			shape->AlphaBlend = true;
			nlinfo("3D: dynlandscape: forced distance fade on shape '%s' (legacy .veget data has AlphaBlend off)", shapeName.c_str());
		}
	}
}

// ****************************************************************************
namespace
{
	// Legacy species-whitelist category of a surface group (deprecated
	// compatibility fallback when the environment cfg has no unified `Veget`
	// rule list; strippable once no cfg declares only the whitelist vars):
	// submerged facets (flat OR steep) use the VegetUnderWater list, dry
	// steep facets the VegetFalaise list, dry flat facets VegetAboveWater.
	// A submerged cliff therefore plants underwater species even though its
	// desc resolved through the falaise (side-texture) lists.
	EVegetSurfaceCategory vegetWhitelistCategory(bool underWater, EVegetSurfaceCategory category)
	{
		return underWater ? EVegetSurfaceCategory::UnderWater : category;
	}

	// True when the desc's distType list offers at least one species allowed
	// by the environment config for the entry: unified rule mode requires a
	// matching `Veget` rule (and, when given, overlap with the bucket's
	// height bounds), legacy mode uses the category whitelist (no
	// whitelist var = unfiltered non-empty list).
	bool vegetDescPlantsAllowedSpecies(const CEnvironmentDefinition* envDef, EVegetSurfaceCategory whitelistCategory,
		const NL3D::CTileVegetableDesc* desc, uint distType, const CVegetBucket* bucket = nullptr)
	{
		const std::vector<CVegetable>& list = desc->getVegetableList(distType);
		if (envDef == nullptr)
			return !list.empty();
		if (envDef->hasVegetRules())
		{
			const float waterZ = DynWater::planeWorldZ();
			for (const CVegetable& veget : list)
			{
				const CVegetRule* rule = envDef->findVegetRule(veget.ShapeName);
				if (rule == nullptr)
					continue;
				if (bucket != nullptr
					&& !vegetRuleOverlapsHeightRange(*rule, bucket->ZMin - waterZ, bucket->ZMax - waterZ))
					continue;
				return true;
			}
			return false;
		}
		if (!envDef->hasVegetSpeciesFilters())
			return !list.empty();
		for (const CVegetable& veget : list)
		{
			if (envDef->allowsVegetSpecies(whitelistCategory, veget.ShapeName))
				return true;
		}
		return false;
	}
} // namespace

// ****************************************************************************
void CDynVegetableBlock::init(CRegionMesh& mesh, CVegetableManager& vegetManager, const CVector& sectorCenter,
	const CDynLandscape& landscape)
{
	nlassert(_ClipBlock == nullptr && _Entries.empty());
	_Center = sectorCenter;
	_Mesh = &mesh;
	_Landscape = &landscape;
	_ClipBlock = vegetManager.createClipBlock();

	const CDynVegetPlacementSet& placements = mesh.m_vegetPlacements;
	for (const CVegetSurfaceGroup& group : placements.Groups)
	{
		const CEnvironmentDefinition* envDef = CMaterialLibrary::instance().getEnvironmentDef(group.Biome);
		if (envDef == nullptr)
			continue;

		// Tile vegetable desc for this (biome, material, category) group: the
		// scanned texture lists mirror the renderer (side textures for steep
		// falaise facets, top textures for flat ones). nullptr = no plantable
		// data (e.g. the material has no vegetable desc in any bank for this
		// biome).
		const NL3D::CTileVegetableDesc* tileVegetDesc = landscape.resolveVegetDescForGroup(group.Biome, group.Material,
			group.Category);
		if (tileVegetDesc == nullptr)
			continue;

		// Cfg species feasibility: a group whose desc offers no allowed
		// species collapses here; unified `Veget` rule mode also skips
		// groups/buckets whose slope/height bounds cannot overlap any rule
		// (no sort block, no commit budget). Legacy fallback uses the
		// category whitelist (no Veget* var = unfiltered list).
		const EVegetSurfaceCategory whitelistCategory = vegetWhitelistCategory(group.UnderWater, group.Category);
		bool plantsAny = false;
		for (uint d = 0; d < NL3D_VEGETABLE_BLOCK_NUMDIST && !plantsAny; ++d)
			plantsAny = vegetDescPlantsAllowedSpecies(envDef, whitelistCategory, tileVegetDesc, d);
		if (!plantsAny)
			continue;

		for (const CVegetBucket& bucket : group.Buckets)
		{
			// Per-bucket feasibility: skip buckets whose slope/height bounds
			// cannot overlap any rule offered in any band (no entry, no sort
			// block, no commit budget). Legacy mode keeps the group check.
			bool bucketPlantsAny = false;
			for (uint d = 0; d < NL3D_VEGETABLE_BLOCK_NUMDIST && !bucketPlantsAny; ++d)
				bucketPlantsAny = vegetDescPlantsAllowedSpecies(envDef, whitelistCategory, tileVegetDesc, d, &bucket);
			if (!bucketPlantsAny)
				continue;

			TBucketEntry entry;
			entry.Bucket = &bucket;
			entry.Biome = group.Biome;
			entry.TileVegetDesc = tileVegetDesc;
			entry.EnvDef = envDef;
			entry.Category = group.Category;
			entry.UnderWater = group.UnderWater;
			// NB: same scale as the stock 2x2 m tile radius. Centered on the
			// real surface (the z=0 Center would offset it by the terrain
			// elevation: wrong pyramid clip + wrong ZSort layer assignment).
			entry.SortBlock = vegetManager.createSortBlock(_ClipBlock, bucket.SurfaceCenter, NL3D_PATCH_TILE_RADIUS);
			_Entries.push_back(entry);
		}
	}
}

// ****************************************************************************
void CDynVegetableBlock::release(CVegetableManager& vegetManager)
{
	// release all Igs, then all Sbs, then the clip block (stock order).
	for (TBucketEntry& entry : _Entries)
	{
		for (uint i = 0; i < NL3D_VEGETABLE_BLOCK_NUMDIST; ++i)
			deleteIg(entry, i, vegetManager);
		if (entry.SortBlock != nullptr)
		{
			vegetManager.deleteSortBlock(entry.SortBlock);
			entry.SortBlock = nullptr;
		}
	}
	_Entries.clear();

	if (_ClipBlock != nullptr)
	{
		vegetManager.deleteClipBlock(_ClipBlock);
		_ClipBlock = nullptr;
	}
	_Mesh = nullptr;
}

// ****************************************************************************
uint CDynVegetableBlock::getIgCount() const
{
	uint count = 0;
	for (const TBucketEntry& entry : _Entries)
		for (uint i = 0; i < NL3D_VEGETABLE_BLOCK_NUMDIST; ++i)
			if (entry.Igs[i] != nullptr)
				++count;
	return count;
}

// ****************************************************************************
void CDynVegetableBlock::deleteIg(TBucketEntry& entry, uint distType, CVegetableManager& vegetManager)
{
	if (entry.Igs[distType] != nullptr)
	{
		vegetManager.deleteIg(entry.Igs[distType]);
		entry.Igs[distType] = nullptr;
	}
}

// ****************************************************************************
void CDynVegetableBlock::createIgForDistType(TBucketEntry& entry, uint distType, CVegetableManager& vegetManager)
{
	nlassert(entry.Igs[distType] == nullptr);

	const bool useRules = entry.EnvDef != nullptr && entry.EnvDef->hasVegetRules();
	const EVegetSurfaceCategory whitelistCategory = vegetWhitelistCategory(entry.UnderWater, entry.Category);

	// Resolve the desc list for this band (stock rule: each distType hosts
	// the vegetables declared for exactly that band) and keep species allowed
	// by the unified `Veget` rules (or the legacy whitelist fallback). In
	// rule mode the species' stock CVegetable is copied locally so the cfg
	// density multiplier never touches the shared desc. Slope control stays
	// with the stock desc angle modulation: generateGroup always receives
	// the real bucket normal, exactly like the stock landscape, so
	// same-name desc entries with different angle types (ground/ceiling
	// variants) keep their distinct placement bands.
	struct TLocalSpecies
	{
		CVegetable Veget;
		const CVegetRule* Rule = nullptr;
	};
	std::vector<TLocalSpecies> allowedVegetables;
	for (const CVegetable& veget : entry.TileVegetDesc->getVegetableList(distType))
	{
		const CVegetRule* rule = nullptr;
		if (useRules)
		{
			rule = entry.EnvDef->findVegetRule(veget.ShapeName);
			if (rule == nullptr)
				continue;
			if (!vegetRuleOverlapsHeightRange(*rule,
					entry.Bucket->ZMin - DynWater::planeWorldZ(), entry.Bucket->ZMax - DynWater::planeWorldZ()))
				continue;
		}
		else if (entry.EnvDef != nullptr && !entry.EnvDef->allowsVegetSpecies(whitelistCategory, veget.ShapeName))
		{
			continue;
		}

		TLocalSpecies local;
		local.Veget = veget;
		local.Rule = rule;
		if (useRules && rule->Density != 1.f)
		{
			local.Veget.Density.Abs *= rule->Density;
			local.Veget.Density.Rand *= rule->Density;
			if (local.Veget.MaxDensity >= 0.f)
				local.Veget.MaxDensity *= rule->Density;
		}
		allowedVegetables.push_back(local);
	}
	if (allowedVegetables.empty())
		return; // nothing for this band: no IG (budget unaffected)

	// Generate candidate UVs stock-style (bucket = generating patch, real
	// bucket normal so the desc's own angle modulation applies), then
	// resolve each candidate to its exact world position and landing facet
	// normal and apply the cfg height gate. Only accepted candidates are
	// reserved and emitted.
	const uint distAddSeed = entry.TileVegetDesc->getVegetableSeed(distType);
	std::vector<std::vector<CVector2f>> instanceUVArray(allowedVegetables.size());
	for (uint v = 0; v < allowedVegetables.size(); ++v)
	{
		allowedVegetables[v].Veget.generateGroup(entry.Bucket->Center,
			entry.Bucket->Normal, entry.Bucket->Area, v + distAddSeed, instanceUVArray[v]);
	}

	struct TCandidate
	{
		CVector Pos;
		CVector Normal;
	};
	std::vector<std::vector<TCandidate>> acceptedInstances(allowedVegetables.size());
	const float waterZ = DynWater::planeWorldZ();
	bool anyAccepted = false;
	for (uint v = 0; v < allowedVegetables.size(); ++v)
	{
		const TLocalSpecies& species = allowedVegetables[v];
		const std::vector<CVector2f>& instanceUV = instanceUVArray[v];
		std::vector<TCandidate>& accepted = acceptedInstances[v];
		accepted.reserve(instanceUV.size());
		for (uint j = 0; j < instanceUV.size(); ++j)
		{
			CVector instancePos, instanceNormal;
			vegetBucketResolvePosition(*entry.Bucket, instanceUV[j], instancePos, instanceNormal);
			// Height gate only (0/1): slope control is the stock desc angle
			// modulation, evaluated by generateGroup above.
			if (useRules && species.Rule != nullptr
				&& evaluateVegetRuleWeight(*species.Rule, instancePos.z - waterZ) <= 0.f)
				continue;
			TCandidate candidate;
			candidate.Pos = instancePos;
			candidate.Normal = instanceNormal;
			accepted.push_back(candidate);
		}
		if (!accepted.empty())
			anyAccepted = true;
	}
	if (!anyAccepted)
		return; // all candidates rejected by rules: no IG

	CVegetableInstanceGroup* vegetIg = vegetManager.createIg(entry.SortBlock);
	entry.Igs[distType] = vegetIg;

	// Water state of the surface group: submerged facets plant in the
	// underwater layer (stock CVegetable::UnderWater), dry ones above.
	// Buckets whose member triangles straddle the water plane emulate the
	// stock IntersectWater state: their instances render without the ZSort
	// distance fade (stock tiles intersecting a water shape, see
	// CVegetableManager::getRdrPassInfoForShape).
	CVegetable::TVegetableWater waterState = entry.UnderWater ? CVegetable::UnderWater : CVegetable::AboveWater;
	if (vegetBucketStraddlesWaterPlane(*entry.Bucket, waterZ))
		waterState = CVegetable::IntersectWater;

	// Remap every emitted shape's Tex0 into the merged atlas BEFORE compiling
	// the first instance of it (Tex0 is copied into the vegetable VBs at
	// compile time), and force the distance-fade pass on shapes whose legacy
	// .veget data lacks the AlphaBlend flag. Both no-op (idempotent) for
	// shapes already handled.
	nlassert(_Landscape != nullptr);
	for (uint v = 0; v < allowedVegetables.size(); ++v)
	{
		if (acceptedInstances[v].empty())
			continue;
		const std::string& shapeName = allowedVegetables[v].Veget.ShapeName;
		_Landscape->ensureVegetShapeAtlasRemap(shapeName, entry.Biome);
		_Landscape->ensureVegetShapeDistanceFade(shapeName);
	}

	CVegetableInstanceGroupReserve vegetIgReserve;
	for (uint v = 0; v < allowedVegetables.size(); ++v)
	{
		allowedVegetables[v].Veget.reserveIgAddInstances(vegetIgReserve, waterState,
			(uint)acceptedInstances[v].size());
	}
	vegetManager.reserveIgCompile(vegetIg, vegetIgReserve);

	// Then generate the real instances from the cached accepted positions.
	// Lighting: white ambient, diffuse shade from the landing facet slope;
	// water state from the surface group (submerged facets plant underwater,
	// straddling buckets use the IntersectWater no-fade state).
	const CRGBAF ambientF(1.f, 1.f, 1.f, 1.f);
	const float blendDistMax = (distType + 1) * NL3D_VEGETABLE_BLOCK_ELTDIST;
	// NB: the "late-create fade" experiment (shift the blend window to start
	// at the current distance when the IG would be visible at creation) was
	// tried and DISABLED: it is only needed for fresh blocks materializing at
	// 20-50 m, which do not visibly pop when walking once the band walk uses
	// the same reference as the alpha, and it makes vegetation
	// fade out when a voxel is edited near the view center (block recreated
	// under the camera -> blendDist = dist -> alpha drops). Stock formula
	// kept.
	for (uint v = 0; v < allowedVegetables.size(); ++v)
	{
		const CVegetable& veget = allowedVegetables[v].Veget;
		const std::vector<TCandidate>& accepted = acceptedInstances[v];
		for (const TCandidate& candidate : accepted)
		{
			const CVector& instancePos = candidate.Pos;
			const CVector& instanceNormal = candidate.Normal;

			// surface-aligned basis (stock style: K up the facet normal,
			// I/J in the surface plane)
			CVector K = instanceNormal;
			CVector I = K ^ CVector(0.f, 0.f, 1.f);
			if (I.norm() < 0.01f)
				I = CVector(1.f, 0.f, 0.f);
			I.normalize();
			CVector J = K ^ I;
			J.normalize();

			CMatrix instanceMat;
			instanceMat.setRot(I, J, K);
			instanceMat.setPos(instancePos);

			const float shade = 0.35f + 0.65f * std::max(0.f, instanceNormal.z);
			const CRGBAF diffuseF(shade, shade, shade, 1.f);

			veget.generateInstance(vegetIg, instanceMat, ambientF, diffuseF, blendDistMax,
				waterState, CVegetableUV8());
		}
	}

	// If the ig is empty, delete him. This optimize rendering because no
	// useless ig are tested for rendering (stock rule).
	if (vegetIg->isEmpty())
	{
		vegetManager.deleteIg(vegetIg);
		entry.Igs[distType] = nullptr;
	}
}

// ****************************************************************************
void CDynVegetableBlock::update(const CVector& viewCenter, CVegetableManager& vegetManager, sint& budget)
{
	for (TBucketEntry& entry : _Entries)
	{
		if (entry.SortBlock == nullptr)
			continue;

		// compute new distance type from the bucket SURFACE center (stock
		// incremental band walk over the squared-distance LUT). NB: must be
		// the real surface position — the quantized Center is z=0 (noise seed
		// only) and would inflate distances by the terrain elevation, firing
		// band swaps mid-band at full alpha (the close-pop bug).
		const float sqrDist = (viewCenter - entry.Bucket->SurfaceCenter).sqrnorm();
		uint newDistType = entry.CurDistType;
		while (newDistType > 0 && sqrDist < DynVBSqrDistLUT.Array[newDistType])
			--newDistType;
		while (newDistType < NL3D_VEGETABLE_BLOCK_NUMDIST && sqrDist > DynVBSqrDistLUT.Array[newDistType + 1])
			++newDistType;
		if (newDistType == entry.CurDistType)
			continue;

		if (newDistType > entry.CurDistType)
		{
			// receding: release IGs [CurDistType, newDistType)
			for (uint i = entry.CurDistType; i < newDistType; ++i)
				deleteIg(entry, i, vegetManager);
			entry.SortBlock->updateSortBlock(vegetManager);
			entry.CurDistType = (uint8)newDistType;
		}
		else
		{
			// approaching: create IGs [newDistType, CurDistType). All-or-
			// nothing per entry so the committed state stays coherent: when
			// the budget cannot cover the whole band change, the entry keeps
			// its current state and retries next frame.
			uint needed = 0;
			for (uint i = newDistType; i < entry.CurDistType; ++i)
			{
				// per-band feasibility using the bucket slope/height bounds:
				// a band whose desc offers no rule overlapping the bucket
				// creates no instances and must not consume budget
				if (vegetDescPlantsAllowedSpecies(entry.EnvDef,
						vegetWhitelistCategory(entry.UnderWater, entry.Category), entry.TileVegetDesc, i, entry.Bucket))
					++needed;
			}
			if ((sint)needed > budget)
				continue;
			for (uint i = newDistType; i < entry.CurDistType; ++i)
				createIgForDistType(entry, i, vegetManager);
			entry.SortBlock->updateSortBlock(vegetManager);
			entry.CurDistType = (uint8)newDistType;
			budget -= (sint)needed;
		}
	}
}

// ****************************************************************************
void CDynLandscape::clearVegetableBlocks()
{
	if (!m_vegetableBlocks.empty() && _VegetableManager != nullptr)
	{
		OptFastFloorBegin();
		_VegetableManager->lockBuffers();
		for (auto& kv : m_vegetableBlocks)
			kv.second->release(*_VegetableManager);
		_VegetableManager->unlockBuffers();
		OptFastFloorEnd();
	}
	for (auto& kv : m_vegetableBlocks)
		delete kv.second;
	m_vegetableBlocks.clear();
}

// ****************************************************************************
void CDynLandscape::createVegetableBlock(uint lod, TGenericSectorId sectorId, CRegionMesh& mesh)
{
	// sector center (same origin/scale conventions as renderRegions)
	NLMISC::CVectorI sectorPosI;
	CSectorLod::idToPos(lod, sectorId, sectorPosI);
	const float sideSize = CSectorLod::getSideSize(lod);
	const CVector center(float(sectorPosI.x) * sideSize + sideSize * 0.5f,
		float(sectorPosI.y) * sideSize + sideSize * 0.5f,
		float(sectorPosI.z) * sideSize);

	CDynVegetableBlock* block = new CDynVegetableBlock;
	block->init(mesh, *_VegetableManager, center, *this);
	if (block->getEntryCount() == 0)
	{
		// nothing plantable in this mesh (no soil groups or empty vegetable
		// descs): don't keep an empty block around, the structural sync would
		// otherwise erase/recreate it every frame.
		block->release(*_VegetableManager);
		delete block;
		return;
	}
	m_vegetableBlocks[std::make_pair(lod, sectorId)] = block;
}

// ****************************************************************************
void CDynLandscape::setVegetableActive(bool enable)
{
	if (!enable && isVegetableActive())
		clearVegetableBlocks();
	enableVegetable(enable);
}

// ****************************************************************************
void CDynLandscape::updateVegetableBlocks(const CVector& viewCenter)
{
	if (_VegetableManager == nullptr || !isVegetableActive())
		return;

	// Structural sync (cheap pass, no NL3D calls): blocks exist for (lod 0/1)
	// sectors whose mesh is in the list and carries a non-empty placement set.
	// NB: deliberately NOT gated on m_displayFactor — the sector transition
	// fades the next mesh in first and the previous one out afterwards, so a
	// factor gate makes vegetation pop in only after the terrain is visible
	// and vanish at fade-out start. Creating at
	// mesh insertion (factor 0, hidden under the still-visible previous mesh)
	// and erasing only at mesh removal (the replacement block is populated by
	// then) keeps vegetation continuous across LOD transitions. Recreate on
	// mesh pointer change (re-extraction = new placement data), release when
	// the sector left the list.
	std::vector<std::pair<uint, TGenericSectorId>> toErase;
	std::vector<std::pair<uint, TGenericSectorId>> toCreate;
	for (uint lod = 0; lod < LOD_COUNT && lod <= 1; ++lod)
	{
		for (auto& kv : m_regionsList[lod])
		{
			CRegionMesh* mesh = static_cast<CRegionMesh*>(kv.second.getPtr());
			if (mesh == nullptr || mesh->m_vegetPlacements.empty())
				continue;
			auto blockIt = m_vegetableBlocks.find(std::make_pair(lod, kv.first));
			if (blockIt == m_vegetableBlocks.end())
				toCreate.push_back(std::make_pair(lod, kv.first));
			else if (blockIt->second->getMesh() != mesh)
			{
				toErase.push_back(std::make_pair(lod, kv.first)); // replaced below
				toCreate.push_back(std::make_pair(lod, kv.first));
			}
		}
	}
	for (auto& kv : m_vegetableBlocks)
	{
		auto meshIt = m_regionsList[kv.first.first].find(kv.first.second);
		if (meshIt == m_regionsList[kv.first.first].end())
		{
			toErase.push_back(kv.first);
			continue;
		}
		CRegionMesh* mesh = static_cast<CRegionMesh*>(meshIt->second.getPtr());
		if (mesh == nullptr || mesh->m_vegetPlacements.empty())
			toErase.push_back(kv.first);
	}
	// dedup (a replaced key appears in both passes)
	std::sort(toErase.begin(), toErase.end());
	toErase.erase(std::unique(toErase.begin(), toErase.end()), toErase.end());

	if (toErase.empty() && toCreate.empty() && m_vegetableBlocks.empty())
		return; // nothing to do this frame: no lock window at all

	// Commit window (stock discipline): updateDriver, lock, ops, unlock; the
	// OptFastFloor window is required by CVegetable::generateGroup.
	_VegetableManager->updateDriver(_Driver);
	OptFastFloorBegin();
	_VegetableManager->lockBuffers();

	// release stale blocks first (frees vegetable VB space before allocations)
	for (const auto& key : toErase)
	{
		auto blockIt = m_vegetableBlocks.find(key);
		if (blockIt != m_vegetableBlocks.end())
		{
			blockIt->second->release(*_VegetableManager);
			delete blockIt->second;
			m_vegetableBlocks.erase(blockIt);
		}
	}
	for (const auto& key : toCreate)
	{
		auto meshIt = m_regionsList[key.first].find(key.second);
		if (meshIt == m_regionsList[key.first].end())
			continue;
		CRegionMesh* mesh = static_cast<CRegionMesh*>(meshIt->second.getPtr());
		createVegetableBlock(key.first, key.second, *mesh);
	}

	// Ring-band updates for all live blocks, under the per-frame IG budget.
	// Near-first ordering: the budget must never feed far blocks (e.g. refills
	// after structural churn) before the near field, whose band creates are
	// the visible ones — a starved near entry creates its IG mid-band, at
	// partial/full alpha, i.e. a pop.
	sint budget = (sint)g_maxVegetCommit;
	// Near blocks get a dedicated budget pool so a freshly (re)created near
	// block fills completely in its creation frame: the old block is erased
	// in the same commit window, so a budget-deferred fill renders 1-3 frames
	// of bare terrain over unchanged ground — the "veget blink" on near voxel
	// edits. Far blocks don't need the guarantee (their
	// creates land at alpha ~0 anyway). Pool = 2x the shared budget covers a
	// full sector refill (a 16 m lod0 sector needs up to 64 buckets x 4 bands
	// = 256 IGs) plus margin.
	sint nearBudget = 2 * (sint)g_maxVegetCommit;
	static const float VegetNearFillDist2 = NL3D_VEGETABLE_DEFAULT_DIST_MAX * NL3D_VEGETABLE_DEFAULT_DIST_MAX;
	{
		static std::vector<std::pair<float, CDynVegetableBlock*>> orderedBlocks; // reused buffer, main thread only
		orderedBlocks.clear();
		orderedBlocks.reserve(m_vegetableBlocks.size());
		for (auto& kv : m_vegetableBlocks)
			orderedBlocks.emplace_back((kv.second->getCenter() - viewCenter).sqrnorm(), kv.second);
		std::sort(orderedBlocks.begin(), orderedBlocks.end(),
			[](const std::pair<float, CDynVegetableBlock*>& a, const std::pair<float, CDynVegetableBlock*>& b)
			{ return a.first < b.first; });
		for (auto& orderedBlock : orderedBlocks)
		{
			if (orderedBlock.first <= VegetNearFillDist2)
				orderedBlock.second->update(viewCenter, *_VegetableManager, nearBudget);
			else
				orderedBlock.second->update(viewCenter, *_VegetableManager, budget);
		}
	}

	_VegetableManager->unlockBuffers();
	OptFastFloorEnd();
}

// ****************************************************************************
// Debug probe: dump everything the stock planting pipeline needs, so a
// client session can validate the data pipeline end to end.
void CDynLandscape::dumpVegetableData() const
{
	nlinfo("DYNVEGET: dump begin (vegetableActive=%d, density=%.3f)", isVegetableActive(), getVegetableDensity());

	const CTileBank& tileBank = TileBank;
	// Per-bank tileset dump: desc file, per-DistType vegetable shapes.
	auto dumpBank = [&](const char* label, const CTileBank& bank)
	{
		const uint numTileSets = bank.getTileSetCount();
		nlinfo("DYNVEGET: %u tilesets in the %s", numTileSets, label);
		for (uint ts = 0; ts < numTileSets; ++ts)
		{
			const CTileSet* tileSet = bank.getTileSet(sint(ts));
			if (tileSet == nullptr)
				continue;

			const std::string& tileSetName = tileSet->getName();
			const std::string& descFileName = tileSet->getTileVegetableDescFileName();
			const CTileVegetableDesc& vegDesc = tileSet->getTileVegetableDesc();

			if (vegDesc.empty())
			{
				nlinfo("DYNVEGET: tileset '%s' vegetDesc='%s' EMPTY", tileSetName.c_str(), descFileName.c_str());
				continue;
			}

			for (uint distType = 0; distType < NL3D_VEGETABLE_BLOCK_NUMDIST; ++distType)
			{
				const std::vector<CVegetable>& vegetableList = vegDesc.getVegetableList(distType);
				if (vegetableList.empty())
					continue;

				std::string shapes;
				for (const CVegetable& veget : vegetableList)
				{
					// Shape availability through the manager cache. NB: shapes are
					// normally registered by initTileVegetableDescs (called from
					// initTileBanks / loadVegetSideBanks at flushTiles time);
					// getVegetableShape only lazily loads what is missing.
					CVegetableShape* shape = _VegetableManager->getVegetableShape(veget.ShapeName);
					shapes += veget.ShapeName + (shape != nullptr ? "[ok]" : "[FAIL]") + " ";
				}
				nlinfo("DYNVEGET: tileset '%s' vegetDesc='%s' distType=%u seed=%u count=%u: %s",
					tileSetName.c_str(), descFileName.c_str(), distType,
					vegDesc.getVegetableSeed(distType), (uint)vegetableList.size(), shapes.c_str());
			}
		}
	};

	// Main TileBank: the texture source (texture binding for the (biome,
	// material) surface groups). Dumped for reference; the vegetable descs
	// resolve from the biome banks below.
	dumpBank("main TileBank (texture source)", tileBank);
	for (auto& kv : m_vegetSideBanks)
	{
		const std::string label = NLMISC::toString("biome %u vegetable bank", (uint)kv.first);
		dumpBank(label.c_str(), *kv.second);
	}

	// Material -> desc resolution (the same lookup CDynVegetableBlock::init
	// uses), to see which vegetable desc each (biome, material) surface group
	// ends up with — flat facets and steep falaise facets resolve through
	// different texture lists.
	CMaterialLibrary& materialLibrary = CMaterialLibrary::instance();
	nlinfo("DYNVEGET: %u environments, %u materials", materialLibrary.getMaxEnvironmentId() + 1, materialLibrary.getMaxMaterialId() + 1);

	// Effective microvegetation placement rules per biome (unified `Veget`
	// list, or legacy category whitelist fallback when no list is declared).
	for (uint envId = 0; envId <= materialLibrary.getMaxEnvironmentId(); ++envId)
	{
		const CEnvironmentDefinition* envDef = materialLibrary.getEnvironmentDef(envId);
		if (envDef == nullptr)
			continue;
		if (!envDef->hasVegetRules())
		{
			nlinfo("DYNVEGET: env=%u '%s' LEGACY whitelist mode (filters=%d above=%u under=%u falaise=%u)",
				envId, envDef->getName(), envDef->hasVegetSpeciesFilters() ? 1 : 0,
				(uint)envDef->getVegetSpeciesFilter(EVegetSurfaceCategory::AboveWater).size(),
				(uint)envDef->getVegetSpeciesFilter(EVegetSurfaceCategory::UnderWater).size(),
				(uint)envDef->getVegetSpeciesFilter(EVegetSurfaceCategory::Falaise).size());
			continue;
		}
		const std::vector<CVegetRule>& rules = envDef->getVegetRules();
		nlinfo("DYNVEGET: env=%u '%s' unified Veget rules=%u (legacyVegetFilters=%d ignored)",
			envId, envDef->getName(), (uint)rules.size(), envDef->hasVegetSpeciesFilters() ? 1 : 0);
		for (const CVegetRule& rule : rules)
		{
			if (rule.HasHeight)
			{
				nlinfo("DYNVEGET:   rule shape='%s' height=%.2f..%.2f density=%.3f",
					rule.ShapeName.c_str(), rule.HeightMin, rule.HeightMax, rule.Density);
			}
			else
			{
				nlinfo("DYNVEGET:   rule shape='%s' height=any density=%.3f",
					rule.ShapeName.c_str(), rule.Density);
			}
		}
	}

	// Material -> desc resolution (the same lookup CDynVegetableBlock::init
	// uses), to see which vegetable desc each (biome, material) surface group
	// ends up with - flat facets and steep falaise facets resolve through
	// different texture lists.
	for (uint matId = 0; matId <= materialLibrary.getMaxMaterialId(); ++matId)
	{
		const CMaterialDefinition* matDef = materialLibrary.getMaterialDef(matId);
		if (matDef == nullptr)
			continue;

		for (uint envId = 0; envId <= materialLibrary.getMaxEnvironmentId(); ++envId)
		{
			const CMaterialTextureSet* textureSet = matDef->getTextureSet(envId);
			if (textureSet == nullptr || (textureSet->m_textures.empty() && textureSet->m_texturesSides.empty()
					&& textureSet->m_texturesTop.empty()))
				continue;

			const CTileVegetableDesc* resolvedFlat = resolveVegetDescForGroup((Voxel::BiomeType)envId, (Voxel::MaterialType)matId,
				EVegetSurfaceCategory::AboveWater);
			const CTileVegetableDesc* resolvedFalaise = resolveVegetDescForGroup((Voxel::BiomeType)envId, (Voxel::MaterialType)matId,
				EVegetSurfaceCategory::Falaise);
			const uint16 renderTile = textureSet->m_textures.empty() ? 0xFFFFu : textureSet->m_textures[0].pickVariation(0);
			nlinfo("DYNVEGET: material '%s' env=%u -> flat vegetDesc %s, falaise vegetDesc %s (main-bank tile %u)",
				matDef->getName(), envId,
				resolvedFlat != nullptr ? "OK" : "none",
				resolvedFalaise != nullptr ? "OK" : "none",
				(uint)renderTile);
		}
	}

	// Live block inventory: answers "does lod 1 carry vegetation
	// blocks?" and gives the (lod, sector) <-> block <-> IG coverage map.
	nlinfo("DYNVEGET: %u live vegetable blocks", (uint)m_vegetableBlocks.size());
	for (auto& kv : m_vegetableBlocks)
	{
		const CVector& c = kv.second->getCenter();
		NLMISC::CVectorI sectorPosI;
		CSectorLod::idToPos(kv.first.first, kv.first.second, sectorPosI);
		nlinfo("DYNVEGET: block lod=%u sector=(%d,%d) center=(%.2f,%.2f,%.2f) entries=%u igs=%u",
			kv.first.first, sectorPosI.x, sectorPosI.y,
			c.x, c.y, c.z, kv.second->getEntryCount(), kv.second->getIgCount());
	}

	nlinfo("DYNVEGET: dump end");
}

// ****************************************************************************
// Debug probe: exercise the full stock reserve/add commit path and the
// dyn_renderveget render hook with hand-planted instances.
void CDynLandscape::vegetTest(const CVector& pos, const CVector& normal, const std::string& shapeName, uint count,
	Voxel::BiomeType biome)
{
	if (_VegetableManager == nullptr)
	{
		nlwarning("DYNVEGET: no vegetable manager (vegetables not enabled?)");
		return;
	}

	// Remap the probe shape into its merged-atlas quarter before the IG
	// compiles (defaults to jungle biome when the caller passes nothing).
	ensureVegetShapeAtlasRemap(shapeName, biome);
	ensureVegetShapeDistanceFade(shapeName);

	CVegetableShape* shape = _VegetableManager->getVegetableShape(shapeName);
	if (shape == nullptr)
	{
		nlwarning("DYNVEGET: shape '%s' not found (CPath lookup/BNP problem)", shapeName.c_str());
		return;
	}

	CVegetable veget;
	veget.ShapeName = shapeName;
	veget.registerToManager(_VegetableManager);

	_VegetableManager->updateDriver(_Driver);

	OptFastFloorBegin();
	_VegetableManager->lockBuffers();

	CVegetableClipBlock* clipBlock = _VegetableManager->createClipBlock();
	CVegetableSortBlock* sortBlock = _VegetableManager->createSortBlock(clipBlock, pos, 50.f);
	CVegetableInstanceGroup* ig = _VegetableManager->createIg(sortBlock);

	CVegetableInstanceGroupReserve reserve;
	veget.reserveIgAddInstances(reserve, CVegetable::AboveWater, count);
	_VegetableManager->reserveIgCompile(ig, reserve);

	// Surface-aligned basis (stock patch style: I/J in the surface plane, K up)
	CVector K = normal.normed();
	CVector I = K ^ CVector(0.f, 0.f, 1.f);
	if (I.norm() < 0.01f)
		I = CVector(1.f, 0.f, 0.f);
	I.normalize();
	CVector J = K ^ I;
	J.normalize();

	CMatrix instanceMatrix;
	instanceMatrix.setRot(I, J, K);

	const CRGBAF white(1.f, 1.f, 1.f, 1.f);
	for (uint i = 0; i < count; ++i)
	{
		// spread the instances in a small grid around pos so a bunch is visible
		CMatrix mat = instanceMatrix;
		float dx = (float)(i % 5 - 2) * 0.5f;
		float dy = (float)(i / 5 - 2) * 0.5f;
		mat.setPos(pos + I * dx + J * dy + K * 0.05f);
		veget.generateInstance(ig, mat, white, white, 50.f, CVegetable::AboveWater, CVegetableUV8());
	}

	// Stock parity: CLandscapeVegetableBlock::update() refreshes the sort
	// block after IG add/delete; generateInstance only marks it dirty.
	sortBlock->updateSortBlock(*_VegetableManager);

	_VegetableManager->unlockBuffers();
	OptFastFloorEnd();

	nlinfo("DYNVEGET: vegetTest planted %u x '%s' at (%.2f,%.2f,%.2f)",
		count, shapeName.c_str(), pos.x, pos.y, pos.z);
}

bool clipBV(const CAABBox& bv, const CMatrix& transform, const CPlane* planes, sint nbPlanes)
{
	bool clipped = false;
	CAABBox globalBv = CAABBox::transformAABBox(transform, bv);
	for (sint i = 0; i < nbPlanes; i++)
	{
		// If entirely out.
		if (!globalBv.clipBack(planes[i]))
		{
			clipped = true;
			break;
		}
	}
	return clipped;
}

bool g_renderLegacyLandscape = false;
CMaterial::TTexCoordGenMode g_texCoordGenMode = CMaterial::TexCoordGenObjectSpace;
bool g_useVP = true;
bool g_usePP = true;
bool g_rebuildShaders = false;
float g_tighten = 0.4679f;
// Fragment-stage debug mode selector, staged through the unused x channel of
// the NlDynLandscape. w component (dyn_shaderdebug handler in commands.cpp).
// 0 = production path; 1..6 keep the production VP untouched and bisect the
// fragment stage (see dyn_landscape_fp.glsl header).
float g_shaderDebugMode = 0.f;
Voxel::MaterialType g_discardMaterial = 0xFF;
bool g_clipBV = true;
// Render planted vegetable IGs with the stock manager. On by
// default now that the planting pipeline is live; .dyn_renderveget toggles it
// off for A/B comparison against bare terrain.
bool g_renderVegetables = true;
void CDynLandscape::logVegetStats() const
{
	if (_VegetableManager == nullptr)
	{
		nlinfo("DYNVEGET: stats: no vegetable manager (vegetables not enabled?)");
		return;
	}
	// Block-level state (const map: the pointer is const, the block isn't)
	uint vegetBlocks = 0, vegetEntries = 0, vegetBlockIgs = 0;
	for (auto& kv : m_vegetableBlocks)
	{
		++vegetBlocks;
		vegetEntries += kv.second->getEntryCount();
		vegetBlockIgs += kv.second->getIgCount();
	}
	nlinfo("DYNVEGET: stats: renderVegetables=%d active=%d facesRendered=%u vegetBlocks=%u vegetEntries=%u vegetBlockIgs=%u",
		(int)g_renderVegetables, (int)isVegetableActive(),
		(uint)_VegetableManager->getNumVegetableFaceRendered(),
		vegetBlocks, vegetEntries, vegetBlockIgs);
}
void CDynLandscape::beginRegionDraw()
{
	if (g_useVP && m_VP != NULL)
	{
		bool vpok = _Driver->activeVertexProgram(m_VP);
		nlassert(vpok);
	}
	if (g_usePP && m_PP != NULL)
	{
		bool ppok = _Driver->activePixelProgram(m_PP);
		nlassert(ppok);
	}

	// No user pixel program available (compile failed or disabled): leave the
	// material in the builtin texgen path so the terrain still renders
	// through the driver's builtin programs.
	if (!g_usePP || m_PP == NULL)
	{
		m_Mat.setTexCoordGen(0, true);
		m_Mat.setTexCoordGenMode(0, g_texCoordGenMode);
	}

	m_glslVPActive = (g_useVP && m_VP != NULL && isGLSLProfile(m_VP->profile()));
	m_glslPPActive = (g_usePP && m_PP != NULL && isGLSLProfile(m_PP->profile()));
	// Shared params UBO: the same buffer feeds both stages (block
	// NlDynLandscape declared in both GLSL sources).
	if (m_glslVPActive)
		_Driver->bindUniformBuffer(NL3D::UBBindingVertexProgram, s_LandscapeUB);
	if (m_glslPPActive)
		_Driver->bindUniformBuffer(NL3D::UBBindingPixelProgram, s_LandscapeUB);
}

void CDynLandscape::endRegionDraw()
{
	// unbind user UBOs
	if (m_glslVPActive)
		_Driver->bindUniformBuffer(NL3D::UBBindingVertexProgram, nullptr);
	if (m_glslPPActive)
		_Driver->bindUniformBuffer(NL3D::UBBindingPixelProgram, nullptr);
	m_glslVPActive = false;
	m_glslPPActive = false;

	// reset texture
	m_Mat.setTexture(0, NULL);
	m_Mat.setTexture(1, NULL);
	m_Mat.setTexture(2, NULL);

	// deactivate program
	_Driver->activeVertexProgram(NULL);
	_Driver->activePixelProgram(NULL);
	_Driver->setupModelMatrix(CMatrix::Identity);
}

void CDynLandscape::render(const CVector &refineCenter, const CVector &frontVector, const CPlane pyramid[NL3D_TESSBLOCK_NUM_CLIP_PLANE], bool doTileAddPass /*= false*/, bool doVegetables /*= true*/)
{
	// The stock shadow manager projects its maps after the landscape pass
	// (renderProject); reset the receiver counters for this frame. Reflection
	// passes re-render the scene and skip renderProject, so they must not wipe
	// the counters of the main pass.
	if (!NL3D::CWaterReflectionManager::isAnyRenderingReflection())
		m_ShadowStats.reset();

	if (g_rebuildShaders)
	{
		g_rebuildShaders = false;
		reloadPrograms();
	}

	_Driver->setupFog(_Driver->getFogStart(), _Driver->getFogEnd(), _Driver->getFogColor());

	beginRegionDraw();

	renderRegions(pyramid, NL3D_TESSBLOCK_NUM_CLIP_PLANE);
	renderTransitions(pyramid, NL3D_TESSBLOCK_NUM_CLIP_PLANE);

	endRegionDraw();

	// Probe: stock microvegetation render through the embedded
	// CVegetableManager. No dynamic lightmap in dyn sessions (NULL), sun
	// ambient/diffuse already fed by CDynLandscapeModel::setupVegetableLighting.
	// NB: placed AFTER the buffer unlock below — the stock CLandscape::render
	// releases the VBs at the end of the far/tile passes and only then renders
	// vegetables (landscape.cpp:1231 vs the vegetable section); the manager's
	// updateDriver asserts !isLocked, so the manager render must run outside
	// the frame's VB lock window.
	if (g_renderLegacyLandscape)
		CLandscape::render(refineCenter, frontVector, pyramid, doTileAddPass);
	else
		unlockBuffers();

	if (doVegetables && g_renderVegetables && isVegetableActive() && _VegetableManager != nullptr)
	{
		// The manager's render takes a vector pyramid (stock CLandscape::render
		// builds the same from the tessblock array).
		std::vector<CPlane> vegetPyramid(pyramid, pyramid + NL3D_TESSBLOCK_NUM_CLIP_PLANE);
		// Stock parity: CLandscape::render resets the face counter right before
		// the manager render (landscape.cpp:1820-ish); the manager itself only
		// zeroes it at construction, so without this the counter would just be
		// the max face count ever seen in one frame.
		_VegetableManager->resetNumVegetableFaceRendered();
		_VegetableManager->render(refineCenter, frontVector, vegetPyramid, NULL, _Driver);
		// Probe: log only on change so the log stays readable. The counter
		// is exactly this frame's rendered faces (reset above).
		uint32 faces = _VegetableManager->getNumVegetableFaceRendered();
		static sint32 lastFaces = -1;
		if ((sint32)faces != lastFaces)
		{
			nlinfo("DYNVEGET: render: facesRendered=%u", (uint)faces);
			lastFaces = (sint32)faces;
		}
	}

	renderSelectedVoxel();

	// Minimap capture probe: run the pending top-down pass while the landscape's
	// meshes are unlocked and the driver state is a known baseline. The water
	// reflection pass re-renders the scene with world clip planes enabled (and
	// its own camera), which would cut the top-down view: only the main pass
	// captures.
	if (!NL3D::CWaterReflectionManager::isAnyRenderingReflection())
		dynMinimapCapture().pump(*_Driver, *this, refineCenter);
}

void CDynLandscape::renderRegion(const CRegionMesh* mesh, const CMatrix& matrix)
{
	_Driver->setupModelMatrix(matrix);

	float scale = matrix.getScaleUniform();

	if (g_useVP && m_VP != NULL)
	{
		if (isGLSLProfile(m_VP->profile()))
		{
			// params into the shared user UBO (NlDynLandscape): x = tighten,
			// y = scale, z = displayFactor. MVP/camera state comes from the
			// driver-uploaded builtin UBOs (NlModel/NlCamera); per-vertex
			// register writes are not used in the GLSL path.
			s_LandscapeUB->lock();
			s_LandscapeUB->set(s_LandscapeUBOOffsets.Params, g_tighten, scale, mesh->m_displayFactor, g_shaderDebugMode);
			s_LandscapeUB->unlock();
		}
		else // nelvp fallback (GL1 driver and converted GL3 path): fixed register ids
		{
			_Driver->setUniformMatrix(IDriver::VertexProgram, m_VP->getUniformIndex(CProgramIndex::ModelViewProjection), IDriver::ModelViewProjection, IDriver::Identity);
			_Driver->setUniform1f(IDriver::VertexProgram, 4, g_tighten);
			_Driver->setUniform1f(IDriver::VertexProgram, 5, scale);
			_Driver->setUniformFog(IDriver::VertexProgram, 10);
		}
	}

	if (g_usePP && m_PP != NULL && !isGLSLProfile(m_PP->profile()))
	{
		// xy: fog factor, z:blend factor (arbfp1 fallback only — the GLSL
		// fragment stage takes displayFactor from the UBO and fog state from
		// the NlCamera builtin UBO)
		_Driver->setUniform4f(IDriver::PixelProgram, 2, -1.f / (_Driver->getFogEnd() - _Driver->getFogStart()), _Driver->getFogEnd() / (_Driver->getFogEnd() - _Driver->getFogStart()), mesh->m_displayFactor, 0.f);
	}

	uint submeshesCount = mesh->m_submeshes.size();
	for (uint subIdx = 0; subIdx < submeshesCount; ++subIdx)
	{
		CRegionSubMesh* submesh = mesh->m_submeshes[subIdx];
		if (submesh != nullptr && submesh->m_materialType != g_discardMaterial)
		{
			ITexture* diffuse0 = submesh->DiffuseTop;
			ITexture* diffuse1 = submesh->DiffuseSide;

			if (diffuse0 == nullptr)
				diffuse0 = diffuse1;

			if (diffuse1 == nullptr)
				diffuse1 = diffuse0;

			if (diffuse0 == nullptr)
				continue;

			// Setup material.
			// Setup Diffuse texture of the tile.
			m_Mat.setTexture(0, diffuse0);
			m_Mat.setTexture(1, diffuse1);
			m_Mat.setTexture(2, submesh->AlphaMask != nullptr ? submesh->AlphaMask : diffuse0);

			_Driver->activeVertexBuffer(submesh->m_vb);
			_Driver->activeIndexBuffer(submesh->m_ib);

			//Render of all triangles of the cube
			_Driver->renderTriangles(m_Mat, 0, submesh->m_ib.getNumIndexes() / 3);
		}
	}
}

void CDynLandscape::renderRegions(const CPlane* pyramid, sint nbPlanes)
{
	for (uint i = 0; i < LOD_COUNT; ++i)
	{
		float lodFactor = pow(2.f, float(i));
		float scale = CSectorLod::getVoxelSize(i) * lodFactor;
		float sideSize = CSectorLod::getSideSize(i);
		TRegionModelContainer::const_iterator it = m_regionsList[i].begin();
		TRegionModelContainer::const_iterator end = m_regionsList[i].end();
		while (it != end)
		{
			CRegionMesh* mesh = static_cast<CRegionMesh*>(it->second.getPtr());
			if (mesh->m_displayFactor < 1.f)
			{
				++it;
				continue;
			}

			NLMISC::CVectorI posI;
			CSectorLod::idToPos(i, it->first, posI);
			NLMISC::CVector posF(posI.x * sideSize, posI.y * sideSize, posI.z * sideSize);

			CMatrix mtx;
			mtx.identity();
			mtx.translate(posF);
			mtx.setScale(scale);

			if (g_clipBV && clipBV(mesh->m_bv, mtx, pyramid, nbPlanes))
			{
				++it;
				continue;
			}

			renderRegion(mesh, mtx);

			++it;
		}
	}
}

uint CDynLandscape::renderTopDown(const CVector &center, float extent, sint32 &finestLod, float *outMinZ)
{
	const float halfExtent = extent * 0.5f;
	finestLod = LOD_COUNT;

	struct TMeshDraw
	{
		CRegionMesh *Mesh;
		CMatrix Matrix;
	};

	// Gather the resident meshes overlapping the captured square (x/y only:
	// the z range is derived from them just below) and compute that z range.
	std::vector<TMeshDraw> draws[LOD_COUNT];
	float minZ = FLT_MAX;
	float maxZ = -FLT_MAX;

	for (uint lod = 0; lod < LOD_COUNT; ++lod)
	{
		const float lodFactor = pow(2.f, float(lod));
		const float scale = CSectorLod::getVoxelSize(lod) * lodFactor;
		const float sideSize = CSectorLod::getSideSize(lod);

		TRegionModelContainer::const_iterator it = m_regionsList[lod].begin();
		TRegionModelContainer::const_iterator end = m_regionsList[lod].end();
		for (; it != end; ++it)
		{
			CRegionMesh *mesh = static_cast<CRegionMesh*>(it->second.getPtr());
			if (mesh->m_displayFactor < 1.f)
				continue;

			NLMISC::CVectorI posI;
			CSectorLod::idToPos(lod, it->first, posI);
			const NLMISC::CVector posF(posI.x * sideSize, posI.y * sideSize, posI.z * sideSize);

			CMatrix mtx;
			mtx.identity();
			mtx.translate(posF);
			mtx.setScale(scale);

			// World-space mesh bounds, from the mesh-local bounding box.
			const CAABBox worldBv = CAABBox::transformAABBox(mtx, mesh->m_bv);
			const CVector bvMin = worldBv.getMin();
			const CVector bvMax = worldBv.getMax();
			if (bvMax.x < center.x - halfExtent || bvMin.x > center.x + halfExtent)
				continue;
			if (bvMax.y < center.y - halfExtent || bvMin.y > center.y + halfExtent)
				continue;

			minZ = std::min(minZ, bvMin.z);
			maxZ = std::max(maxZ, bvMax.z);

			TMeshDraw draw;
			draw.Mesh = mesh;
			draw.Matrix = mtx;
			draws[lod].push_back(draw);
		}
	}

	if (maxZ < minZ)
	{
		if (outMinZ != nullptr)
			*outMinZ = FLT_MAX;
		return 0; // nothing resident in the captured square
	}
	// Lowest gathered terrain, for the caller's water gate: no captured
	// column can be under water when even the lowest mesh stays above the
	// plane (docs/DynWater.md).
	if (outMinZ != nullptr)
		*outMinZ = minZ;

	// Top-down camera: the NeL 2D view basis (columns +X, +Z, -Y — the same
	// rotation CDriverUser::setMatrixMode2D uses), so world +X maps to the image
	// right, +Y to the image top (north up) and the view looks down -Z. An
	// identity rotation would look along world +Y instead. The eye sits above
	// the tallest captured mesh, so the whole height span fits between the near
	// and far planes; setupViewMatrixEx takes the position from \a eye, the
	// matrix position is ignored.
	const float margin = 5.f + extent * 0.02f;
	const CVector eye(center.x, center.y, maxZ + margin);
	const float znear = 1.f;
	const float zfar = (eye.z - minZ) + margin;

	CMatrix view;
	view.identity();
	view.setRot(CVector(1.f, 0.f, 0.f), CVector(0.f, 0.f, 1.f), CVector(0.f, -1.f, 0.f), true);
	_Driver->setupViewMatrixEx(view, eye);

	CMatrix proj;
	proj.ortho(-halfExtent, halfExtent, -halfExtent, halfExtent, znear, zfar);
	_Driver->setFrustumMatrix(proj);

	// Fixed map lighting: the minimap image must be the same at noon and at
	// midnight, but raw albedo flattens the relief, so swap the sun (time of
	// day) and the handed-off point lights (the player's lamp) for the shader's
	// constant north-west hillshade. The flag lives in the shared landscape UBO;
	// the per-frame point-light handoff rewrites the whole vec4 next frame, but
	// clear it here anyway so nothing after the capture inherits it.
	s_LandscapeUB->lock();
	s_LandscapeUB->set(s_LandscapeUBOOffsets.LightingParams, 0.f, 1.f, 0.f, 0.f);
	s_LandscapeUB->unlock();

	// The map pass writes the per-pixel lod tag into the alpha channel (tagged
	// pixels get alpha = tag / 255, see the fragment stage). The landscape
	// material has blending enabled for the world's transition fades, and a
	// low-alpha fragment would blend the terrain colour toward the background;
	// every mesh drawn here is fully displayed (displayFactor == 1), so opaque
	// blending was a no-op. Disable it for the pass so the tag only reaches the
	// alpha channel, and restore the material afterwards.
	m_Mat.setBlend(false);

	beginRegionDraw();

	uint meshCount = 0;
	// Coarse lods first, finest last. The depth buffer is cleared between
	// lods: the finest resident mesh always wins over a coarser one, while
	// areas only covered by a coarse mesh keep their image. Inside one lod the
	// depth test resolves self occlusion.
	for (sint lod = LOD_COUNT - 1; lod >= 0; --lod)
	{
		if (draws[lod].empty())
			continue;
		// Tag this lod's pixels (alpha) so the capture can tell, per pixel,
		// which lod produced the image and never replace a finer stored pixel
		// with a coarser one (see CDynMinimapCapture::takePassLod).
		s_LandscapeUB->lock();
		s_LandscapeUB->set(s_LandscapeUBOOffsets.LightingParams, 0.f, 1.f,
			float(CDynMinimapCapture::LodTagBase + lod), 0.f);
		s_LandscapeUB->unlock();
		_Driver->clearZBuffer();
		for (uint i = 0; i < draws[lod].size(); ++i)
		{
			renderRegion(draws[lod][i].Mesh, draws[lod][i].Matrix);
			++meshCount;
		}
		// The loop descends, so the last non-empty lod is the finest one the
		// pass actually rendered.
		finestLod = lod;
	}

	endRegionDraw();
	m_Mat.setBlend(true);

	s_LandscapeUB->lock();
	s_LandscapeUB->set(s_LandscapeUBOOffsets.LightingParams, 0.f, 0.f, 0.f, 0.f);
	s_LandscapeUB->unlock();

	return meshCount;
}

void CDynLandscape::markMinimapDirtyForSector(uint lod, TGenericSectorId sectorId)
{
	if (lod >= LOD_COUNT)
		return;

	TRegionModelContainer::const_iterator it = m_regionsList[lod].find(sectorId);
	if (it == m_regionsList[lod].end())
		return;
	const CRegionMesh *mesh = static_cast<const CRegionMesh*>(it->second.getPtr());
	if (mesh == nullptr)
		return;

	// Same sector placement math as renderTopDown(): the map is world-anchored,
	// so the dirty tiles are the ones the mesh's world AABB overlaps.
	const float lodFactor = pow(2.f, float(lod));
	const float scale = CSectorLod::getVoxelSize(lod) * lodFactor;
	const float sideSize = CSectorLod::getSideSize(lod);

	NLMISC::CVectorI posI;
	CSectorLod::idToPos(lod, sectorId, posI);
	const NLMISC::CVector posF(posI.x * sideSize, posI.y * sideSize, posI.z * sideSize);

	CMatrix mtx;
	mtx.identity();
	mtx.translate(posF);
	mtx.setScale(scale);

	const CAABBox worldBv = CAABBox::transformAABBox(mtx, mesh->m_bv);
	dynMinimapCapture().markDirtyRect(worldBv.getMin(), worldBv.getMax(), "regen");
}

bool CDynLandscape::hasTransitioningMesh(const NLMISC::CVector &center, float extent) const
{
	const float halfExtent = extent * 0.5f;

	// Same mesh gather as renderTopDown(), but looking for the meshes that
	// pass must NOT draw (a sector transition in flight).
	for (uint lod = 0; lod < LOD_COUNT; ++lod)
	{
		const float lodFactor = pow(2.f, float(lod));
		const float scale = CSectorLod::getVoxelSize(lod) * lodFactor;
		const float sideSize = CSectorLod::getSideSize(lod);

		TRegionModelContainer::const_iterator it = m_regionsList[lod].begin();
		TRegionModelContainer::const_iterator end = m_regionsList[lod].end();
		for (; it != end; ++it)
		{
			const CRegionMesh *mesh = static_cast<const CRegionMesh*>(it->second.getPtr());
			if (mesh == nullptr || mesh->m_displayFactor >= 1.f)
				continue;

			NLMISC::CVectorI posI;
			CSectorLod::idToPos(lod, it->first, posI);
			const NLMISC::CVector posF(posI.x * sideSize, posI.y * sideSize, posI.z * sideSize);

			CMatrix mtx;
			mtx.identity();
			mtx.translate(posF);
			mtx.setScale(scale);

			const CAABBox worldBv = CAABBox::transformAABBox(mtx, mesh->m_bv);
			const CVector bvMin = worldBv.getMin();
			const CVector bvMax = worldBv.getMax();
			if (bvMax.x < center.x - halfExtent || bvMin.x > center.x + halfExtent)
				continue;
			if (bvMax.y < center.y - halfExtent || bvMin.y > center.y + halfExtent)
				continue;
			return true;
		}
	}
	return false;
}

void CDynLandscape::renderTransitions(const CPlane* pyramid, sint nbPlanes)
{
	for (auto& transition : m_transitionsList)
	{
		if (transition->m_previousFactor < 1.f)
		{
			uint lod = transition->m_previousLod;
			float lodFactor = pow(2.f, float(lod));
			float scale = CSectorLod::getVoxelSize(lod) * lodFactor;
			float sideSize = CSectorLod::getSideSize(lod);

			for (uint i = 0; i < transition->m_previousMeshes.size(); ++i)
			{
				CRegionMesh* mesh = static_cast<CRegionMesh*>(transition->m_previousMeshes[i].getPtr());
				NLMISC::CVectorI posI;
				CSectorLod::idToPos(lod, transition->m_previousSectorIds[i], posI);
				NLMISC::CVector posF(posI.x * sideSize, posI.y * sideSize, posI.z * sideSize);

				CMatrix mtx;
				mtx.identity();
				mtx.translate(posF);
				mtx.setScale(scale);

				if (g_clipBV && clipBV(mesh->m_bv, mtx, pyramid, nbPlanes))
				{
					continue;
				}

				renderRegion(mesh, mtx);
			}
		}
		else if(transition->m_nextFactor < 1.f)
		{
			uint lod = transition->m_nextLod;
			float lodFactor = pow(2.f, float(lod));
			float scale = CSectorLod::getVoxelSize(lod) * lodFactor;
			float sideSize = CSectorLod::getSideSize(lod);

			for (uint i = 0; i < transition->m_nextMeshes.size(); ++i)
			{
				CRegionMesh* mesh = static_cast<CRegionMesh*>(transition->m_nextMeshes[i].getPtr());
				NLMISC::CVectorI posI;
				CSectorLod::idToPos(lod, transition->m_nextSectorIds[i], posI);
				NLMISC::CVector posF(posI.x * sideSize, posI.y * sideSize, posI.z * sideSize);

				CMatrix mtx;
				mtx.identity();
				mtx.translate(posF);
				mtx.setScale(scale);

				if (g_clipBV && clipBV(mesh->m_bv, mtx, pyramid, nbPlanes))
				{
					continue;
				}

				renderRegion(mesh, mtx);
			}
		}
	}
}

// ***************************************************************************
void CDynLandscape::receiveShadowMapDyn(IDriver* drv, CShadowMap* shadowMap,
	const CVector& casterPos, const CMaterial& shadowMat)
{
	if (drv == nullptr || shadowMap == nullptr || shadowMap->getTexture() == nullptr)
		return;

	// Defensive: renderProject() is skipped during reflection passes, but the
	// overlay must never leak into one (docs/DynShadows.md).
	if (CWaterReflectionManager::isAnyRenderingReflection())
		return;

	// Shadow world bounds and world projection basis, built exactly as
	// CShadowMapManager::renderProject() does for a receiver.
	CAABBox shadowWorldBB = shadowMap->LocalBoundingBox;
	shadowWorldBB.setCenter(shadowWorldBB.getCenter() + casterPos);

	CMatrix worldProjMat = shadowMap->LocalProjectionMatrix;
	worldProjMat.setPos(worldProjMat.getPos() + casterPos);
	CMatrix wsTextMat = worldProjMat;
	wsTextMat.invert();

	// World clip planes. Stock CShadowPolyReceiver keeps the back side of
	// plane * translate(-casterPos); the driver keeps dot(plane, point) >= 0,
	// so pass the negated plane (see setClipPlane / gl_ClipDistance).
	std::vector<CPlane> worldClipPlanes;
	worldClipPlanes.resize(std::min((uint)shadowMap->LocalClipPlanes.size(), (uint)6));
	CMatrix casterOffset;
	casterOffset.setPos(-casterPos);
	for (uint i = 0; i < worldClipPlanes.size(); ++i)
		worldClipPlanes[i] = (shadowMap->LocalClipPlanes[i] * casterOffset).inverted();

	// Copy the stock material (shadow texture, clamp texture, color/fade,
	// blend/alpha/depth state) and apply the stock landscape receiver z bias.
	m_ShadowMat = shadowMat;
	if (!m_ShadowMat.isUserTexMatEnabled(0))
		m_ShadowMat.enableUserTexMat(0, true);
	if (!m_ShadowMat.isUserTexMatEnabled(1))
		m_ShadowMat.enableUserTexMat(1, true);
	m_ShadowMat.setZBias(-0.02f);

	for (uint i = 0; i < worldClipPlanes.size(); ++i)
	{
		drv->setClipPlane(i, worldClipPlanes[i]);
		drv->enableClipPlane(i, true);
	}

	CShadowMapProjector projector;
	projector.setWorldSpaceTextMat(wsTextMat);

	++m_ShadowStats.ShadowCount;
	if (worldClipPlanes.size() > m_ShadowStats.ClipPlaneCount)
		m_ShadowStats.ClipPlaneCount = (uint32)worldClipPlanes.size();

	for (uint lod = 0; lod < LOD_COUNT; ++lod)
	{
		const float lodFactor = pow(2.f, float(lod));
		const float scale = CSectorLod::getVoxelSize(lod) * lodFactor;
		const float sideSize = CSectorLod::getSideSize(lod);

		for (TRegionModelContainer::const_iterator it = m_regionsList[lod].begin(); it != m_regionsList[lod].end(); ++it)
		{
			CRegionMesh* mesh = static_cast<CRegionMesh*>(it->second.getPtr());
			// Skip sector transitions: the fading previous/next pair overlaps,
			// so drawing both would double-darken.
			if (mesh == nullptr || mesh->m_displayFactor < 1.f)
				continue;

			CVectorI posI;
			CSectorLod::idToPos(lod, it->first, posI);
			CVector posF(posI.x * sideSize, posI.y * sideSize, posI.z * sideSize);

			CMatrix mtx;
			mtx.identity();
			mtx.translate(posF);
			mtx.setScale(scale);

			// Only draw resident meshes overlapping the caster's shadow bounds.
			const CAABBox worldBv = CAABBox::transformAABBox(mtx, mesh->m_bv);
			if (!worldBv.intersect(shadowWorldBB))
				continue;

			++m_ShadowStats.MeshCount;

			projector.applyToMaterial(mtx, m_ShadowMat);
			drv->setupModelMatrix(mtx);

			for (CRegionSubMesh* submesh : mesh->m_submeshes)
			{
				if (submesh == nullptr || submesh->m_materialType == g_discardMaterial)
					continue;
				const uint32 indexCount = submesh->m_ib.getNumIndexes();
				if (submesh->m_vb.getNumVertices() == 0 || indexCount < 3)
					continue;

				drv->activeVertexBuffer(submesh->m_vb);
				drv->activeIndexBuffer(submesh->m_ib);
				drv->renderTriangles(m_ShadowMat, 0, indexCount / 3);

				++m_ShadowStats.DrawCount;
				m_ShadowStats.TriangleCount += indexCount / 3;
			}
		}
	}

	// Restore the baseline: disable the planes we enabled, drop the caster
	// texture references and leave the model matrix as endRegionDraw() does.
	for (uint i = 0; i < worldClipPlanes.size(); ++i)
		drv->enableClipPlane(i, false);
	m_ShadowMat.setTexture(0, nullptr);
	m_ShadowMat.setTexture(1, nullptr);
	drv->setupModelMatrix(CMatrix::Identity);
}

// ***************************************************************************
void CDynLandscape::logShadowStats() const
{
	nlinfo("DYNSHADOW: reflection=%d lastShadows=%u meshes=%u draws=%u tris=%u clipPlanes=%u",
		(int)CWaterReflectionManager::isAnyRenderingReflection(),
		m_ShadowStats.ShadowCount, m_ShadowStats.MeshCount, m_ShadowStats.DrawCount,
		m_ShadowStats.TriangleCount, m_ShadowStats.ClipPlaneCount);
}

void CDynLandscape::setDriver(NL3D::IDriver *drv)
{
	if (_Driver != drv)
	{
		CLandscape::setDriver(drv);
		deletePrograms();
		setupPrograms();
	}
}

void CDynLandscape::deletePrograms()
{
	delete m_VP;
	m_VP = NULL;
	delete m_PP;
	m_PP = NULL;
}

void CDynLandscape::reloadPrograms()
{
	// Snapshot the currently-loaded sources; restored below if the freshly
	// read files fail to compile. Single attempt per set (no infinite retry
	// loop in render()): on double failure the terrain falls back to the
	// builtin programs until a later dyn_rebuildshaders succeeds.
	std::string lastVPSource, lastPPSource, lastVPGLSL, lastPPGLSL;
	lastVPSource.swap(m_VPSource);
	lastPPSource.swap(m_PPSource);
	lastVPGLSL.swap(m_VPGLSLBody);
	lastPPGLSL.swap(m_PPGLSLBody);

	readShaderFiles();
	deletePrograms();
	if (setupPrograms())
	{
		nlinfo("3D: dynlandscape shaders reloaded (profile delta: VP %s, PP %s)",
			programProfileName(m_VP ? m_VP->profile() : NL3D::IProgram::nelvp),
			programProfileName(m_PP ? m_PP->profile() : NL3D::IProgram::arbfp1));
		return;
	}
	if (!lastVPSource.empty() || !lastPPSource.empty() || !lastVPGLSL.empty() || !lastPPGLSL.empty())
	{
		// new sources unusable: restore the previous snapshot and rebuild once
		m_VPSource.swap(lastVPSource);
		m_PPSource.swap(lastPPSource);
		m_VPGLSLBody.swap(lastVPGLSL);
		m_PPGLSLBody.swap(lastPPGLSL);
		if (setupPrograms())
		{
			nlwarning("3D: dynlandscape new shaders failed to compile; previous programs restored");
			return;
		}
	}
	m_VP = NULL;
	m_PP = NULL;
	nlwarning("3D: dynlandscape shaders unavailable after reload attempt; using builtin programs until the next rebuild");
}

void CDynLandscape::addVPGLSLSources()
{
	if (m_VPGLSLBody.empty())
		return;

	// glsl300esv — linked single-stage source (primary with the GL3 driver,
	// which forces m_LinkedMegaShaders=true on desktop; also the GLES3 path).
	// OnlyUBOs: the linked path rejects default-block uniforms —
	// all params go through the "NlDynLandscape" user UBO block. The NlModel
	// object UBO provides modelViewProjection and implies the camera UBO
	// (inverseProjectionBasis used by the synthesized ecPos) and the light
	// table.
	{
		IProgram::CSource *source = new IProgram::CSource();
		source->Features.MaterialFlags = CProgramFeatures::TextureStages;
		source->Features.OnlyUBOs = true;
		source->Features.UsesObjectUBO = true;
		source->UniformBufferFormats[NL3D::UBBindingVertexProgram] = s_LandscapeUBFormat;
		source->Profile = IProgram::glsl300esv;
		source->DisplayName = "glsl300esv/dyn_landscape";
		source->setSource(std::string(GLSLVPPrefix300es) + m_VPGLSLBody);
		m_VP->addSource(source);
	}
	// glsl330v — SSO fallback (desktop separable programs)
	{
		IProgram::CSource *source = new IProgram::CSource();
		source->Features.MaterialFlags = CProgramFeatures::TextureStages;
		source->Features.OnlyUBOs = true;
		source->Features.UsesObjectUBO = true;
		source->UniformBufferFormats[NL3D::UBBindingVertexProgram] = s_LandscapeUBFormat;
		source->Profile = IProgram::glsl330v;
		source->DisplayName = "glsl330v/dyn_landscape";
		source->setSource(std::string(GLSLVPPrefixSSO) + m_VPGLSLBody);
		m_VP->addSource(source);
	}
}

void CDynLandscape::addPPGLSLSources()
{
	if (m_PPGLSLBody.empty())
		return;

	// glsl300esf — linked single-stage source (primary, same as VP). Fog
	// state comes from the camera UBO, the sun from light table entry 0
	// (nlLights[0]); no PPL uniforms are used (SupportPPL stays off).
	{
		IProgram::CSource *source = new IProgram::CSource();
		source->Features.MaterialFlags = CProgramFeatures::TextureStages;
		source->Features.OnlyUBOs = true;
		source->Features.UsesLightTableUBO = true;
		source->Features.UsesCameraUBO = true;
		source->UniformBufferFormats[NL3D::UBBindingPixelProgram] = s_LandscapeUBFormat;
		source->Profile = IProgram::glsl300esf;
		source->DisplayName = "glsl300esf/dyn_landscape";
		source->setSource(std::string(GLSLFPPrefix300es) + m_PPGLSLBody);
		m_PP->addSource(source);
	}
	// glsl330f — SSO fallback (desktop separable programs)
	{
		IProgram::CSource *source = new IProgram::CSource();
		source->Features.MaterialFlags = CProgramFeatures::TextureStages;
		source->Features.OnlyUBOs = true;
		source->Features.UsesLightTableUBO = true;
		source->Features.UsesCameraUBO = true;
		source->UniformBufferFormats[NL3D::UBBindingPixelProgram] = s_LandscapeUBFormat;
		source->Profile = IProgram::glsl330f;
		source->DisplayName = "glsl330f/dyn_landscape";
		source->setSource(std::string(GLSLFPPrefixSSO) + m_PPGLSLBody);
		m_PP->addSource(source);
	}
}

bool CDynLandscape::setupPrograms()
{
	initLandscapeUBO();

	m_VP = new CVertexProgram();
	// nelvp — GL1 fallback (all drivers; note: m_VP != NULL even if the
	// GLSL sources below are absent so the legacy path always works)
	{
		IProgram::CSource *source = new IProgram::CSource();
		//source->Features.MaterialFlags = CProgramFeatures::TextureStages;
		source->Profile = IProgram::nelvp;
		source->setSourcePtr(m_VPSource.c_str());
		source->ParamIndices["modelViewProjection"] = 0;
		source->ParamIndices["tighten"] = 4;
 		source->ParamIndices["scale"] = 5;
		source->ParamIndices["fog"] = 10;
// 		source->ParamIndices["tileOffset"] = 5;

		m_VP->addSource(source);
	}
	// hand-authored GLSL (data/shaders/dyn_landscape_vp.glsl) — GL3 primary
	addVPGLSLSources();
	if (!_Driver->compileVertexProgram(m_VP))
	{
		nlwarning("3D: No supported vertex program for dynlandscape");

		delete m_VP;
		m_VP = NULL;
		delete m_PP;
		m_PP = NULL;
		return false;
	}
	else
	{
		nldebug("3D: dynlandscape vertex program available (%s)", programProfileName(m_VP->profile()));
	}

	m_PP = new CPixelProgram();
	// arbfp1 — GL1 fallback; this legacy path retains sun-only lighting because
	// it has no custom landscape point-light UBO.
	{
		IProgram::CSource *source = new IProgram::CSource();
		source->Features.MaterialFlags = CProgramFeatures::TextureStages;
		source->Profile = IProgram::arbfp1;
		source->setSourcePtr(m_PPSource.c_str());
		m_PP->addSource(source);
	}
	// hand-authored GLSL (data/shaders/dyn_landscape_fp.glsl) — GL3 primary
	addPPGLSLSources();
	if (!_Driver->compilePixelProgram(m_PP))
	{
		nlwarning("3D: No supported pixel program for dynlandscape");

		delete m_PP;
		m_PP = NULL;
		return false;
	}
	else
	{
		nldebug("3D: dynlandscape pixel program available (%s)", programProfileName(m_PP->profile()));
	}
	return true;
}

void CDynLandscape::renderSelectedVoxel()
{
	if (!CDynContinent::MAP->isVoxelSelected())
		return;

	CVector pos(CDynContinent::MAP->voxelUnderCursor());
	pos *= TLoadingSector::VoxelSize; // back to worlds coordinates
	pos -= (CVector(TLoadingSector::VoxelSize*.5f, TLoadingSector::VoxelSize*.5f, TLoadingSector::VoxelSize*.5f));
	CMatrix mtx;
	mtx.identity();
	mtx.translate(pos);
	_Driver->setupModelMatrix(mtx);

	//Material needed by the fonction of render triangles
	CMaterial mat;
	mat.initUnlit();
	mat.setSrcBlend(CMaterial::srcalpha);
	mat.setDstBlend(CMaterial::invsrcalpha);
	mat.setZFunc(CMaterial::always);
	mat.setColor(CRGBA(50, 255, 255, 150)); //Set a color to the material

	//Must determinate the format for vertex
	//Later we'll see that we could add other informations as the color for exemple
	CVertexBuffer vb;
	vb.setVertexFormat(CVertexBuffer::PositionFlag);
	vb.setNumVertices(8);
	{
		CVertexBufferReadWrite vba;
		vb.lock(vba);
		vba.setVertexCoord(0, CVector(0.0f, 0.0f, 0.0f));
		vba.setVertexCoord(1, CVector(TLoadingSector::VoxelSize, 0.0f, 0.0f));
		vba.setVertexCoord(2, CVector(TLoadingSector::VoxelSize, 0.0f, TLoadingSector::VoxelSize));
		vba.setVertexCoord(3, CVector(0.0f, 0.0f, TLoadingSector::VoxelSize));
		vba.setVertexCoord(4, CVector(0.0f, TLoadingSector::VoxelSize, 0.0f));
		vba.setVertexCoord(5, CVector(TLoadingSector::VoxelSize, TLoadingSector::VoxelSize, 0.0f));
		vba.setVertexCoord(6, CVector(TLoadingSector::VoxelSize, TLoadingSector::VoxelSize, TLoadingSector::VoxelSize));
		vba.setVertexCoord(7, CVector(0.0f, TLoadingSector::VoxelSize, TLoadingSector::VoxelSize));
	}
	//Now we can set to active our vertex buffer
	_Driver->activeVertexBuffer(vb);

	CIndexBuffer pbQuad1;
	pbQuad1.setNumIndexes(24);
	{
		CIndexBufferReadWrite iba1;
		pbQuad1.lock(iba1);
		//With vertex we can now make some lines for cube
		iba1.setLine(0, 0, 1); //front
		iba1.setLine(2, 1, 2); //front
		iba1.setLine(4, 2, 3); //right
		iba1.setLine(6, 3, 0); //right
		iba1.setLine(8, 4, 0); //top
		iba1.setLine(10, 5, 1); //top
		iba1.setLine(12, 6, 2); //bottom
		iba1.setLine(14, 7, 3); //bottom
		iba1.setLine(16, 4, 5); //left
		iba1.setLine(18, 5, 6); //left
		iba1.setLine(20, 6, 7); //behind
		iba1.setLine(22, 7, 4); //behind
	}

	//Active index buffer
	_Driver->activeIndexBuffer(pbQuad1);
	//Render of all triangles of the cube
	_Driver->renderLines(mat, 0, pbQuad1.getNumIndexes() / 2);
}

float CDynLandscape::getCameraCollision(const CVector &start, const CVector &end, float radius, bool cone)
{
	// TODO: use map deferred command
	return CDynContinent::MAP->castRay(start, end);
}

// ***************************************************************************
float CDynLandscape::getRayCollision(const CVector &start, const CVector &end)
{
	// TODO: use map deferred command
	return CDynContinent::MAP->castRay(start, end);
}
