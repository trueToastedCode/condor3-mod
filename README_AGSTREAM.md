# Autogen streaming (beats the 32-bit memory limit)

`src/agstream.c` (option `ENABLE_AGSTREAM`, on by default) switches Condor's own autogen loading off and streams the autogen of the
current landscape from the 64-bit helper `c3helper.exe` (repo condor3-helper, git submodule `external/condor3-helper`, see its README
and docs/; the mod also takes the protocol `c3h_proto.h` and the client `c3h_client.c` from there).

- The game normally holds every autogen tile of a 4 x 4 tile window as one model, mesh kept twice (CPU + GPU): 2.3 GB in flight for
  OrlyDemo, crash for a 3x denser copy. With streaming: 0.9 GB / 1.3 GB, same look.
- Chunks of 1.44 km (dense ones split down to 90 m), 4 levels of detail per chunk (the landscape's detail sets from `Autogen/lods.txt`,
  else vertex clustering), chosen by distance from the camera: L19 to 3 km, the tile's coarsest real level (L17) out to the 15 km
  range, generated "blobs" only where nothing real exists. All of it in `<game>/postfx/agstream.txt` (written with comments on the
  first start, reloaded while the game runs). Textures and GPU buffers pooled, uploads through our own staging resources.
- CPU copies of full-detail chunks (needed for the collision test) only within 1 km of the glider; a chunk that comes closer later is
  loaded again with its copy. Paris (OrlyParisDemoV2, L19 to 3.5 km): 1.4 GB address space instead of 2.85 GB.
- Stutters: the CPU side of a chunk model (game objects, arrays, bounds) is built on the stream thread like the game's own cache thread
  does, the collision trees only for LOD 0 chunks within 500 m of the glider (also on the stream thread), and models are destroyed
  there too. The main thread (`AgStream_FrameTick`, HUD hook) only uploads textures and 4 MB buffer pieces and hooks models into the
  game's list, within a time budget per frame (`budget`, 3 ms). Slow frames are logged with their cause in agstream.log.
- Big landscapes (more than 64 autogen tiles, e.g. Oahu: 69 tiles, 22.7 GB of C3D, 12353 textures): the helper cuts a tile in a
  background thread (low disk priority) the first time one of its chunks is wanted, nearest first; meanwhile it answers "pending"
  and the mod streams other chunks. Dense chunks are split like on small landscapes (max 20 MB); the pieces get chunk indices the mod
  learns from a "layout" answer (protocol v5/v6, `C3hLandscape.max_chunks`). Each cut tile goes to a cache file
  `<game>/postfx/agcache/<landscape>/tXXXYYY.c3hc` (chunk table, textures, coarse levels) and `tXXXYYY.fine` (L19 and finer, ~90 %
  of the bytes), checked against the source files' size and time, so the next flight knows every cached tile at OPEN. The cache does
  not grow without end: once a second the mod sends the camera position; fine files farther than `cache_fine_km` (30), both files
  farther than `cache_keep_km` (60) are deleted (never within `range` + `ahead` + 5 km), and a tile that is wanted again is cut again
  (the same chunks in the same slots; only the fine part when the coarse one is still there). At OPEN: caches of landscapes that are
  gone, out-of-date and left-over files are deleted. Last resorts before writing: at most `cache_gb` (200) for all landscapes, at
  least `cache_min_free_gb` (20) free (the least recently flown landscape goes first, then the tiles farthest from the camera).
  Texture ids: as many as there are texture files.
- Memory of the 64-bit helper: chunk answers (from the cache files) and texture files are kept as long as the machine can spare the
  memory (at most half the RAM; a fifth of the RAM, at least 2.5 GB, always stays available, the least recently used goes first).
  Once a second the mod sends the chunks it will want when the camera is `ahead` metres (default 2000) closer; the helper cuts their
  tiles and loads them and their textures into its memory before they are asked for.
- Measured on Oahu (Windows, HDD, i5-7500, 16 GB): first visit of a dense tile 8-28 s in the background, no chunk dropped any more
  (was up to 219 MB and dropped), 3 minutes of "flight" (60 m/s) with 17 frames over 30 ms of ~10800, one caused by streaming.
- Without `c3helper.exe` next to Condor.exe (or with `enable 0` in `<game>/postfx/agstream.txt`) the game behaves as before.
- Install: `scripts/build_docker.sh` builds `build/d3dx.dll` and `build/c3helper.exe` (fetches the submodule if needed), then `scripts/postfx.sh install`
  / `scripts\postfx.bat install "C:\Condor3"` copies it next to Condor.exe.
- Remote commands (postfx/cmd.txt): `ag` streaming state + frame statistics, `vm` address-space use (`vm auto on|off`: every 10 s,
  off by default since walking the address space stalls), `vmbig` big allocations with their first bytes.
- Logs: `<game>/postfx/agstream.log`, `<game>/postfx/c3helper.log`.
- `scripts/viewshots.sh <views> [wait]`: visit absolute positions in a running (paused) flight and take screenshots.
