// DynLandscape fragment stage — hand-authored GLSL port of dyn_landscape.arbfp1
// (!!ARBfp1.0).
//
// PROFILE-NEUTRAL BODY: no #version, no varying declarations, no precision
// statements and no uniform block declarations in this file.
// CDynLandscape::setupPrograms() prepends the per-profile prefix
// (glsl330 SSO or glsl300es linked) that declares the varyings and the
// 'fragColor' output, and the GL3 driver injects the builtin uniform blocks
// (NlCamera + NlLightTable via Features.UsesCameraUBO/UsesLightTableUBO) and
// the user "NlDynLandscape" params block (insertBuiltinHeaders) — none of
// those may be declared here.
//
// Consumed varyings : ecPos (NeL-space eye position), texCoord0 (scaled
//                     object position * per-submesh repeat factor,
//                     triplanar source coordinates),
//                     texCoord1 (triplanar blend weights),
//                     texCoord2 ((object normal, w = per-vertex alpha)).
// Samplers          : sampler0 / sampler1 / sampler2 (CProgramIndex::Sampler0/1/2
//                     names) so the driver auto-binds material stage textures 0/1/2.
// Consumed builtins : fogColor, fogParams, cameraWorldPos, specularTexMtx
//                     (NlCamera); nlLights[0] is the sun. User UBO members landscapeParams
//                     (vec4: x = tighten [unused here], y = scale [unused
//                     here], z = displayFactor, w = DEBUG MODE — see below).
//                     landscapeLightingParams.x is the explicit count of
//                     landscapePointLights entries, not the render traversal's
//                     per-object light table; .y = 1 swaps the sun and point
//                     lights for a fixed north-west hillshade in the production
//                     path (minimap capture: time-of-day independent, relief
//                     still readable); .z = LodTagBase + lod while the minimap
//                     capture draws that lod, written into the alpha channel so
//                     the tile store knows the lod of every captured pixel.
//
// Semantics ported from the assembly:
//   triplanar fetch: texture 1 on the X plane (coord zy, weight TEX1.x),
//   Y plane (coord zx, weight TEX1.y), and Z plane (coord yx, weight
//   TEX1.z) where the plane selector picks texture 0 for normal.z > 0
//   (floor) and texture 1 otherwise (ceiling) — asm SLT/ABS/CMP chain.
//   lighting: nlLights[0] ambient + diffuse, plus attenuated diffuse from
//             the frame-scoped dynamic point-light handoff.
//   fog: MAD_SAT/LRP linear pair == builtin applyFog linear branch.
//   alpha: texCoord2.w * displayFactor (asm c[2].z).
//
// DEBUG MODES (landscapeParams.w, set in-game via 'dyn_shaderdebug <n>',
// staged by dyn_landscape.cpp g_shaderDebugMode): all debug modes pin
// alpha = 1 so blending cannot hide the tested component.
//   0 — production path (exactly the ported asm semantics).
//   1 — flat magenta: "does this pipeline draw anything at all?"
//   2 — unlit textured: raw triplanar color, no light, no fog.
//       "texture plumbing + VP TEX0/1/2 varyings", then test lighting...
//   3 — lighting only: green base + sun and handed-off point-light
//       contributions, no textures, no fog. "is lighting data usable?"
//   4 — fog only: grayscale fog factor, no textures, no light.
//       "is ecPos / fogParams math sane?"
//   5 — texcoords as color: fract(texCoord0.xyz). "is VP TEX0 sane?"
//   6 — production color, alpha forced to 1. "is the alpha chain
//       (texCoord2.w * displayFactor) black/zero in production?"
//   7 — triplanar weights as color: abs(texCoord1.rgb) (R = X-plane wall
//       weight, G = Y-plane wall weight, B = Z-plane floor weight).
//       Slopes must show B fading into R/G up a cliff; everywhere-blue
//       with no rotation = the weights never arrive (VP/interface bug),
//       sane rotation but broken production blend = FP blend math bug.
//   8 — object normal as color: abs(texCoord2.rgb). Flat ground must be
//       green-dominant (0,1,0); cliffs red/blue-dominant. Paints the
//       delivered normal varying (the weights' source data).
//   9 — variation index as color: texCoord0.w = the bound tile's 0-based
//       index inside the material's variation pool (staged per submesh into
//       the Empty channel .y by bindRegionMeshTexture, forwarded by the VP;
//       -1/unbound paints dark gray). Two adjacent patches showing the SAME
//       color render the SAME texture image — the direct view for spotting
//       accidental repeats (variant-count fold collisions, region-seam
//       repeats). Set via 'dyn_variationdebug'.
//
// (An earlier, unrelated mode 9 "variation mirror bits" view existed for a
// per-submesh mirror variety feature, reverted 2026-11-22: the mirror-orientation
// junctions stayed visible wherever two near-identical variant tiles met,
// producing triangle-shaped sampling seams. The variation scheme now relies on
// the world-cell torus slot tables only — system reference:
// docs/DynLandscapeTextureVariations.md.)

vec3 dynLandscapeLighting(vec3 normal, vec3 worldPos)
{
	float sunNdl = clamp(dot(normal, -nlLights[0].dirOrPos), 0.0, 1.0);
	vec3 lighting = nlLights[0].ambient.rgb + nlLights[0].diffuse.rgb * sunNdl;
	int lightCount = int(landscapeLightingParams.x + 0.5);
	for (int i = 0; i < lightCount; ++i)
	{
		vec3 toLight = landscapePointLights[i].positionRange.xyz - worldPos;
		float distanceSquared = dot(toLight, toLight);
		float range = landscapePointLights[i].positionRange.w;
		if (distanceSquared <= 0.000001 || distanceSquared > range * range)
			continue;

		float distanceToLight = sqrt(distanceSquared);
		float ndl = max(dot(normal, toLight / distanceToLight), 0.0);
		float fade = clamp((range - distanceToLight)
			/ max(range - landscapePointLights[i].diffuse.a, 0.0001), 0.0, 1.0);
		vec4 attenuationCoefficients = landscapePointLights[i].attenuation;
		float attenuation = attenuationCoefficients.x
			+ attenuationCoefficients.y * distanceToLight
			+ attenuationCoefficients.z * distanceSquared;
		lighting += landscapePointLights[i].diffuse.rgb * ndl * fade / max(attenuation, 0.0001);
	}
	return lighting;
}

vec3 dynLandscapeWorldPosition()
{
	return pzbCameraPos + (specularTexMtx * vec4(ecPos.xyz, 0.0)).xyz;
}

// Fixed map lighting: the minimap capture must not follow the time of day, but
// pure albedo flattens the image (relief disappears). This constant "sun" from
// the north-west (NeL is Z-up; world +X is east, +Y is north) gives a stable
// hillshade: flat ground lands around 0.83, slopes toward the light reach 1.0
// and slopes away drop to 0.55, which reads as terrain without clipping.
vec3 dynLandscapeMapLighting(vec3 normal)
{
	const vec3 toLight = normalize(vec3(-0.55, 0.55, 0.63));
	float ndl = clamp(dot(normal, toLight), 0.0, 1.0);
	return vec3(0.55) + vec3(0.45) * ndl;
}

void main()
{
	int dbg = int(landscapeParams.w + 0.5);

	if (dbg == 1)
	{
		fragColor = vec4(1.0, 0.0, 1.0, 1.0);
		return;
	}

	if (dbg == 2)
	{
		vec4 raw = texture(sampler1, vec2(texCoord0.z, texCoord0.y)) * texCoord1.x;
		raw += texture(sampler1, vec2(texCoord0.z, texCoord0.x)) * texCoord1.y;
		vec4 zRaw = (texCoord2.z > 0.0)
			? texture(sampler0, vec2(texCoord0.y, texCoord0.x))
			: texture(sampler1, vec2(texCoord0.y, texCoord0.x));
		raw += zRaw * texCoord1.z;
		fragColor = vec4(raw.rgb, raw.a);
		return;
	}

	if (dbg == 3)
	{
		vec3 n1 = normalize(texCoord2.xyz);
		vec3 litDbg = dynLandscapeLighting(n1, dynLandscapeWorldPosition());
		// green base so a fully-black light contribution stays visible as dark green
		fragColor = vec4(vec3(0.0, 0.25, 0.0) + clamp(litDbg, 0.0, 1.0), 1.0);
		return;
	}

	if (dbg == 4)
	{
		float depthDbg = abs(ecPos.y / ecPos.w);
		float fogFactorDbg = clamp((fogParams.t - depthDbg) / (fogParams.t - fogParams.s), 0.0, 1.0);
		fragColor = vec4(vec3(fogFactorDbg), 1.0);
		return;
	}

	if (dbg == 5)
	{
		fragColor = vec4(fract(texCoord0.xyz), 1.0);
		return;
	}

	if (dbg == 7)
	{
		// Triplanar weights as color (same varying the fetches multiply by).
		fragColor = vec4(abs(texCoord1.rgb), 1.0);
		return;
	}

	if (dbg == 8)
	{
		// Object normal as color, straight from the texCoord2 varying.
		fragColor = vec4(abs(texCoord2.xyz), 1.0);
		return;
	}

	if (dbg == 9)
	{
		// Variation index as color (per-submesh bound-tile identity staged
		// in texCoord0.w; see header). cos-palette: the slot cap is 32, so
		// 32 slots spread over the hue wheel (11.25 deg per index) and the
		// same-color = same-image law holds up to the cap; constant per
		// patch since the index is uniform within a submesh.
		// vid < 0 = unbound (dark gray).
		float vid = floor(texCoord0.w + 0.5);
		vec3 palette;
		if (vid < 0.0)
			palette = vec3(0.08);
		else
			palette = 0.5 + 0.5 * cos(6.28318 * (vid / 32.0 + vec3(0.0, 0.33, 0.67)));
		fragColor = vec4(palette, 1.0);
		return;
	}

	// Production path (modes 0 and 6).
	// Normalized normal. The asm transforms with the inverse transpose
	// (state.matrix.modelview.invtrans) into eye space and normalizes;
	// region matrices are unrotated and uniformly scaled, so the object-space
	// direction is already the valid world-space light basis here —
	// normalize the varying directly (documented Phase-3 parity note).
	vec3 n = normalize(texCoord2.xyz);

	// Triplanar diffuse fetch, asm coordinate swizzles replicated exactly
	// (texCoord0.xyz = scaled object position, meters).
	vec3 tp = texCoord0.xyz;

	// X plane: texture 1, coord (z, y), weight texCoord1.x (asm: MUL R2)
	vec4 lit = texture(sampler1, vec2(tp.z, tp.y)) * texCoord1.x;
	// Y plane: texture 1, coord (z, x), weight texCoord1.y (asm: MAD)
	lit += texture(sampler1, vec2(tp.z, tp.x)) * texCoord1.y;
	// Z plane: coord (y, x), weight texCoord1.z; asm picks texture 0 on the
	// floor (normal.z > 0) and texture 1 on the ceiling via SLT/ABS/CMP.
	vec4 zTex = (texCoord2.z > 0.0)
		? texture(sampler0, vec2(tp.y, tp.x))
		: texture(sampler1, vec2(tp.y, tp.x));
	lit += zTex * texCoord1.z;

	// Keep the original sun-only contribution, then add only the current point
	// lights explicitly handed off for this terrain frame. The map flag
	// (landscapeLightingParams.y) swaps in the fixed north-west hillshade
	// instead: the minimap capture must not change with the time of day or the
	// player's lamp, but the relief must stay legible.
	vec3 color;
	if (landscapeLightingParams.y > 0.5)
		color = lit.rgb * dynLandscapeMapLighting(n);
	else
		color = lit.rgb * dynLandscapeLighting(n, dynLandscapeWorldPosition());

	// Fog, linear branch — identical to the GL3 builtin applyFog and to the
	// assembly's MAD_SAT/LRP pair: (fogParams.t - z) / (fogParams.t - fogParams.s)
	// with NeL-space eye depth z = |ecPos.y / ecPos.w|.
	float depth = abs(ecPos.y / ecPos.w);
	float fogFactor = clamp((fogParams.t - depth) / (fogParams.t - fogParams.s), 0.0, 1.0);
	color = mix(fogColor.rgb, color, fogFactor);

	// Alpha: per-vertex alpha times the mesh display factor (asm: c[2].z).
	// The texture-sampled alpha channels of 'lit' are discarded, exactly like
	// the asm's MOV R1.a / MUL R1.a at the end. Mode 6 pins alpha to 1 to
	// test whether the alpha chain itself is the production blackout.
	float alpha = texCoord2.w * landscapeParams.z;
	if (texCoord1.w > 0.5)
	{
		// World-aligned triplanar mask fetch, using the same repeat-scaled
		// object-position basis and triplanar weights as the diffuse. The
		// mask's luminance perturbs the existing linear alpha ramp into an
		// organic, bank-authored boundary without changing mesh or geometry.
		float mask = texture(sampler2, vec2(tp.z, tp.y)).r * texCoord1.x;
		mask += texture(sampler2, vec2(tp.z, tp.x)).r * texCoord1.y;
		vec4 zMask = (texCoord2.z > 0.0)
			? texture(sampler2, vec2(tp.y, tp.x))
			: texture(sampler2, vec2(tp.y, tp.x));
		mask += zMask.r * texCoord1.z;
		alpha = clamp(alpha + (mask - 0.5) * 0.5, 0.0, 1.0);
	}
	if (dbg == 6)
		alpha = 1.0;

	// Map capture lod tag: renderTopDown() sets landscapeLightingParams.z to
	// LodTagBase + lod for the lod it is drawing (map pass only). The capture
	// reads the tag back from the alpha channel to know which lod produced
	// each pixel, so the tile store can refuse a coarser pixel over a finer
	// stored one even when the pass mixes lods across the tile. The store
	// resets alpha to opaque after reading the tag.
	if (landscapeLightingParams.y > 0.5 && landscapeLightingParams.z > 0.5)
		alpha = landscapeLightingParams.z / 255.0;

	fragColor = vec4(color, alpha);
}
