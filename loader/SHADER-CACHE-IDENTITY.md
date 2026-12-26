# Shader cache persistence

## GT7 native pipeline binaries

Under **Shaders → Compiling**, select **Save native pipeline binaries and load them during play**. Use **Prepare recorded pipelines and play** to build the currently recorded pipelines in one session. Subsequent presses of **Play** skip the full startup pass, even if the older splash preference was enabled. Turning the new setting off restores that preference.

On supported drivers shadGT stores native pipeline libraries in the game's driver-keyed binary folder and requests them when a draw needs them. Newly encountered draws can add binaries during play. A driver can supply no binary for a library or reject one later. shadGT falls back to its regular creation path in those cases. New rendering states and driver updates can therefore still incur first-use work. The regular Vulkan pipeline cache has its own setting. Explicit renderer environment overrides still take precedence.

The renderer shares driver payloads across pipelines by binary key. Native binaries can increase memory use on NVIDIA. The renderer selects its fallback on drivers that prefer an internal cache.

## Other shader cache files

The launcher preserves shader caches across game executable, renderer binary and GPU identity changes. This applies to both Release and Diagnostics builds. Setup and Play no longer hash those identities to purge managed CUSA directories, shader archives, else-scope markers or the shader-pack stamp.

Existing `shaders/cache-identity.sha256` files are ignored and left in place. The launcher no longer removes `.outdated` directories through this identity check. No user cache files need to be deleted or migrated for this change.

Portable-cache migration, shader-pack preparation and the game-closed guard remain. A changed shader pack can still prepare new program entries from the user's game files. Executable integrity checks and rebuild records remain separate and are not removed.

This removes the launcher's binary/GPU identity purge, not the renderer's cache-format/version policies or the driver's own pipeline-cache compatibility handling.

The removed `ShaderCacheIdentity` helper and its obsolete deletion tests are no longer part of the launcher source/build. Live shader caches are not touched by the source change or launcher compilation.
