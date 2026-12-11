#pragma once

namespace KeywordManager {

    // Adds the keywords declared by every [Keyword:] rule onto the matching forms.
    // Undoes what the previous call added first, so it is safe to call again on reload.
    // Needs TESDataHandler (kDataLoaded) and ConfigManager::Load() already done.
    // Keywords added at runtime are not saved with the game: call it on every load.
    void Apply();

}
