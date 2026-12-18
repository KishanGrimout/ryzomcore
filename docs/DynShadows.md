# DynShadows

Dynworld dynamic shadows: stock projected shadow maps (entities and selected
flora) are rendered visibly onto dyn terrain through a dyn-owned receiver
overlay. Everything lives in dynworld-owned files; the stock shadow pipeline
(caster selection, generation budget, `renderProject()`) is unchanged.

Validated on the local shard 2026-12-18 (Release client build, `testplayer`
on ring_dev shard 901).

## Ownership

| Concern | Owner |
|---|---|
| Receiver pass, stats, shadow material | `ryzom/client/src/dynworld/dyn_landscape.{h,cpp}` (`CDynLandscape::receiveShadowMapDyn`, `logShadowStats`) |
| Receiver registration + reflection guard, routing | `ryzom/client/src/dynworld/dyn_landscape_model.cpp` (`traverseRender`, `receiveShadowMap`) |
| Flora caster selector | `ryzom/client/src/dynworld/dyn_flora_shadow.{h,cpp}` (`CDynFloraShadowSelector`) |
| Selector ownership, unload/reset cleanup, scan trigger | `ryzom/client/src/dynworld/dyn_landscapeig_manager.{h,cpp}`, `dyn_landscape_user.{h,cpp}` |
| Debug commands | `dyn_shadow [state]`, `dyn_shadowflora [state|on|off|max N|dist D]` (`dyn_landscape_user.cpp`) |

## Receiver design

The stock `CShadowMapManager::renderProject()` calls
`receiver->receiveShadowMap(...)` on registered receivers after the landscape
pass. The stock `CLandscape` receiver's `CShadowPolyReceiver` is empty for dyn
meshes (dyn terrain geometry is not drawn through the stock tessellation), so
the dyn model routes the call to `CDynLandscape::receiveShadowMapDyn`, which:

- Copies the manager-prepared `_ReceiveShadowMaterial` into a per-landscape
  `m_ShadowMat` (shadow texture on user tex mat 0, clamp texture on user tex
  mat 1, shadow color/fade, blend state) and applies the stock landscape
  receiver z-bias `setZBias(-0.02f)`.
- Builds the world projection basis exactly like `renderProject()`:
  `worldProjMat = LocalProjectionMatrix` positioned at `+casterPos`,
  `wsTextMat = worldProjMat.inverted()`, fed to `CShadowMapProjector`.
- Draws the resident `CRegionMesh`/`CRegionSubMesh` geometry directly with the
  stock material semantics: per-mesh model matrix
  (`translate(posF) * scale(scale)`, the same convention as the normal render
  path), `projector.applyToMaterial(mtx, m_ShadowMat)`, active VB/IB +
  `renderTriangles`. Meshes whose world AABB does not overlap the caster's
  shadow world BB (`LocalBoundingBox` + casterPos) are culled.
- Sets the driver clip planes from
  `(LocalClipPlanes[i] * translate(-casterPos)).inverted()` — the driver keeps
  `dot(plane, point) >= 0` (GL `gl_ClipDistance`), the stock CPU receiver keeps
  `plane * vert <= 0`, so the negated plane is the correct convention.
- Skips sector-transition meshes (`m_displayFactor < 1`): the fading
  previous/next pair overlaps, so drawing both would double-darken.
- Skips `g_discardMaterial` submeshes; restores driver state afterwards
  (clip planes disabled, textures 0/1 cleared, identity model matrix).

## Registration and suppression guards

- `CDynLandscapeModel::traverseRender()` registers the receiver with the
  shadow manager only when `canReceiveShadowMap()` **and** not rendering a
  water reflection (`getWaterReflectionManager().isRenderingReflection()`) —
  the stock projection step is skipped during reflection passes.
- `receiveShadowMapDyn` additionally guards against reflection passes.
- The minimap capture never sees the overlay: it renders through
  `CDynLandscape::renderTopDown()`, which draws meshes directly and never
  registers/uses the receiver.
- The water surface is not an overlay target: the receiver draws only dyn
  region meshes, the stock `CWaterShape` ocean surface is untouched.
- The receiver never touches fog or lights: `renderProject()` wraps the
  receiver loop with black fog + `resetLightSetup()`/`enableLight(0, true)`
  and restores after.

## Flora caster selector (`CDynFloraShadowSelector`)

The stock shadow manager allocates one shadow map per enabled caster and
generates at most 8 maps per frame, so enabling every plant would starve
entity shadows. The selector scans the active dyn IG groups near the view
center on a throttled schedule and keeps a bounded set of cast-capable
instances enabled:

- Defaults: max 4 casters, selection radius 30 m, retention radius 1.25x
  (37.5 m hysteresis), scan interval 500 ms, move threshold 2 m, active-score
  bias 0.85 (active casters keep their slot on small movements).
- Filters: `DontCastShadow` instances, `CHrcTrav::Hide` instances, plants
  rooted below the shared water plane minus 0.05 m.
- Capability probe: only shapes whose model sets `IsShadowMapCaster` are
  selected. Each unsupported shape name is logged once and excluded; failed
  enables are logged once.
- Ownership: member of `CDynLandscapeIGManager`, exposed via
  `CDynLandscapeUser::getFloraShadowSelector()`. Casters are released before
  their IG leaves the scene (`unloadZoneIG` → `releaseFromGroup`), on
  `reset`/`removeAllZones`/destructors, and when reception is gated off
  (`enableReceiveShadowMap` → `setReceiveAllowed`). The scan trigger runs
  after `refreshZonesAround` in `refreshLodSectors`.
- Runtime commands: `dyn_shadowflora state|on|off|max N|dist D`,
  `dyn_shadow state` (receiver counters: shadows/meshes/draws/tris/clip
  planes of the last main pass).

## Stock limitation: which flora can cast dynamically

The `IsShadowMapCaster` flag is set **only** by `CMeshInstance`
(`nel/src/3d/mesh_instance.cpp`) and `CSkeletonModel`
(`nel/src/3d/skeleton_model.cpp`). `CMeshMultiLod` never sets it, so
`modelCanCastShadowMap()` is false and the stock shadow manager skips the
instance entirely (a no-op).

- In the stock game, flora shadows are **statically baked**: the
  `ig_lighter`/static-light precompute pipeline bakes sun shadows into
  instance and terrain lighting (`CInstance::StaticLightEnabled`,
  `SunContribution`, `freezeStaticLightSetup`). That is why stock flora look
  shadowed without any dynamic shadow map.
- Shipped cast-capable flora today: only the lakes `SmallFlora`
  `tr_s3_flower_a/b/c` (sheet ids 46128/46384/46640). All BigFlora and the
  desert/forest SmallFlora species are `CMeshMultiLod` and cannot cast
  dynamically.
- Dynamic casting for MultiLOD flora needs a dyn-owned caster (render the
  plant's LOD0 geometry into a stock `CShadowMap` from a dynworld-owned
  transform) — planned in `docs/DYNWORLD_SHADOWS_PLAN.md`.

## Validated runtime results (2026-12-18)

- Player entity shadow renders correctly on dyn terrain: flat sand, dunes,
  grass, cliff edges; soft gray stock look; `dyn_shadow state` counters sane
  (`clipPlanes=6`).
- Lakes (`Position Dyna 21860,-34215,8`, dry shore at the flower cluster):
  selector `active=4/4` with `tr_s3_flower_a/b` at 3.9–11.0 m; flora shadows
  visible on sand (A/B verified with the selector toggled); instance world
  positions match the voxel cache scan exactly (`CInstance::Pos` is
  world-space for dyn IG groups — the group root stays at origin).
- Toggle `dyn_shadowflora off` releases all casters (shadows disappear);
  `on` re-selects; teleporting away releases casters on IG unload with no
  crash; teleporting back re-selects.
- Unsupported shapes logged once each (11 at the lakes, 16 at the forest
  cliff); scan cost ~200–400 groups / ~650–870 instances per 500 ms scan.
- `CTime::getLocalTime()` is milliseconds on Win32 and Unix — the 500 ms
  throttle math is correct as written.

## Open items

- **Intermittent dark ground blobs** (seen 2026-12-17/18 in the desert spawn
  area and at the forest cliff): they vanish when `ClientCfg.Shadows` is off
  and occur with `lastShadows=1` (player map only), are view-angle dependent
  and intermittent. Leading hypothesis: the stock material's clamp-texture
  stage (user tex mat 1, `_ClampTexture` near/far gradient along the light
  axis) is not effective in the dyn draw path, so the shadow map's clamped
  border sampling smears onto mid-distance terrain inside the clip volume.
  Alternative suspect: the GPU clip-plane eye-space conversion
  (`CDriverGL3::setClipPlane`, `_PZBCameraPos` adjustment) — the dyn
  landscape does not use the stock PZB scheme. Needs in-code instrumentation.
- Receiver bbox radius (`getTileNear()*1.5` ≈ 375 m in the sandbox) vs the
  resident range still needs validation; widen if edge meshes fall outside.
- Whether `LocalBoundingBox` is populated for every caster type used by
  entities/animated objects; fall back to a conservative bounds test if a
  caster leaves it empty.
- Separate non-shadow glitch seen in the same areas (white/pink translucent
  streak, dark cone, purple banded cylinder near palms) — persists with
  shadows off; likely a microvegetation/vegetable atlas or material issue,
  tracked in `docs/DynMicroVegetation.md`.
