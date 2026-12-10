# sim_cache
> hook: Where the simulation caches live, and whether the cache writer would accept each location.

Full reference for the `sim_cache` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Where the simulation caches live, and whether the cache writer would accept each location. Returns {ok,scene,cacheBase,baseFromEnvironment,sceneCacheDir?,trustedRoots,simulations:[{name,keyword,cacheDir,defaultLocation,exists,accepted,reason?}],note}. The default location is <cacheBase>/<scene>-<hash>/<name> (macOS: ~/Library/Caches/RISE/scene-caches; RISE_SIMULATION_CACHE_DIR replaces the base). A location with accepted:false needs a trusted root (the user trusts one in the app; the environment lists others). Creates nothing. READ-ONLY.
