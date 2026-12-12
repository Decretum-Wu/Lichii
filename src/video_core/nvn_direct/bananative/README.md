# Banana Native's NVN front end and Vulkan replay

The NVN2 direct renderer (`src/video_core/nvn_direct`) runs a game's NVN calls through
these files instead of the NVN driver and Lichii's Maxwell GPU path.

Origin: Banana Native (https://github.com/hugorosario/BananaNative, by hugorosario), the
Android port of nxnative (https://github.com/seedds/nxnative, by seedds). MIT, see
`LICENSE`; every imported file carries a line naming its origin.

Imported from upstream d154da1 (Banana Native v0.1.1) plus an x86-64 Linux port and its
Mario Kart World fixes (ASTC through a host transcode hook, NVN2 calls MKW makes, the
empty-recording fix, NVN queues as Vulkan queues, texture hooks). Lichii's changes to these
files are marked `Lichii` in their comments. Paths below `dm/` are upstream's.

Upstream's offline shader library is not loaded: every shader comes from Lichii's recompiler
(`nvn_recompile.c`), wrapped as a one-entry library image in memory. Upstream's `DM_*`
diagnostic variables are kept as upstream ships them; they cost nothing when unset.

Not imported: `nvn_dirty.c` (Lichii's write tracking replaces it), `vka_replay.c`,
`vka_driver.c`, `vka_present.c`, `vka_framegen.c` and `lsfg/` (frame generation, GPL),
the Metal and Apple files, upstream's tests and tools.

The separate [acceleration structure sizing query](../nvn_acceleration.c) adapts
[kraibse's Eglantine fix](https://github.com/Eglantine-Community/Eglantine/commit/9e607b6b39).
Welcome Tour uses these estimates to size its memory pools. They are based on the SDK reply
for one geometry with 4,096 instances. Direct does not build or trace acceleration structures.

- FUKKO by Vortex727 (https://github.com/Vortex727/FUKKO)
- VTX-HLE by Vortex727 (https://github.com/Vortex727/FUKKO)

See the [attribution notice](../../../../vtx-hle/NOTICE).

The taskless mesh compute path adapts Marc Lemieux's [Lichii#2369](https://github.com/zortos293/Lichii/pull/2369)
(`07efce46ee`, `a79677ea85`, `aa1ca4a6fc`) to the current nx2 mesh emitter and Direct ABI.
When the logical device disables mesh shaders, a one-dimensional draw uses the guest mesh
bindings in compute and a generated vertex shader reads the result. The output buffer belongs to
the submission. For a single indirect draw, the GPU copies `{count, first}` into its last eight
reserved words. The [argument shader](../../host_shaders/vulkan_nvn_direct_mesh_args.comp)
converts them into dispatch arguments, the first group ID, and draw arguments. A group count
that exceeds the device or buffer limit, or would wrap the group IDs, produces no work.
Task shaders, per-primitive outputs, multi-draw and 3D launches are not handled by this path.
