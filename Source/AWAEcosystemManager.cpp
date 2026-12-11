#include "AWAEcosystemManager.h"

#include <array>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWANotificationManager.h"
#include "AWASchedulerManager.h"
#include "AWASettingsManager.h"

namespace logger = SKSE::log;

// =====================================================================
//  ENGINE ADAPTER
// =====================================================================
//
// Everything that touches the CommonLibSSE API in ways that vary between forks (CommonLibSSE / -NG / AE) lives
// here, isolated: if a name doesn't compile on your CLib version, adjust it in this section only; the rest of
// the file doesn't depend on engine details.
namespace Engine {

    bool GetCellCoords(RE::TESObjectCELL* cell, int& outX, int& outY) {
        if (!cell) {
            return false;
        }

        auto* coords = cell->GetCoordinates();

        if (!coords) {
            return false;
        }

        outX = static_cast<int>(coords->cellX);
        outY = static_cast<int>(coords->cellY);

        return true;
    }

    // Point (x,y) inside a list of Region points (polygon, even-odd rule). A Region's points (RPLD) are in WORLD
    // coordinates.
    bool PointInPolygon(RE::TESRegionPointList& list, float x, float y) {
        std::vector<RE::NiPoint2> points;

        for (auto* point : list) {
            if (point) {
                points.push_back(point->point);
            }
        }

        if (points.size() < 3) {
            return false;
        }

        bool inside = false;

        for (std::size_t i = 0, j = points.size() - 1; i < points.size(); j = i++) {
            const auto& a = points[i];
            const auto& b = points[j];

            if (((a.y > y) != (b.y > y)) && (x < (b.x - a.x) * (y - a.y) / (b.y - a.y) + a.x)) {
                inside = !inside;
            }
        }

        return inside;
    }

    // Region= evaluated PER POINT (not per cell): tests whether (x,y) falls inside the polygon of any of the Regions.
    // Independent of whether the cell has already built its own region list.
    bool PointInAnyRegion(const RE::NiPoint3& pos, RE::TESWorldSpace* ws, const std::vector<RE::TESRegion*>& regions) {
        for (auto* region : regions) {
            if (!region || !region->pointLists) {
                continue;
            }

            if (region->worldSpace && region->worldSpace != ws) {
                continue;
            }

            for (auto* list : *region->pointLists) {
                if (list && PointInPolygon(*list, pos.x, pos.y)) {
                    return true;
                }
            }
        }

        return false;
    }

    RE::BGSLocation* GetCellLocation(RE::TESObjectCELL* cell) { return cell ? cell->GetLocation() : nullptr; }

        // The cell's own EncounterZone (a cell keeps it in its extra data). VERIFY (CLib fork): TESObjectCELL::extraList /
    // ExtraEncounterZone; if it doesn't exist there, this is the only place to adapt.
    RE::BGSEncounterZone* GetCellEncounterZone(RE::TESObjectCELL* cell) {
        if (!cell) {
            return nullptr;
        }

        auto* extra = cell->extraList.GetByType<RE::ExtraEncounterZone>();

        return extra ? extra->zone : nullptr;
    }

    // True when nothing solid lies between the player's eyes and 'point', i.e. a monster standing there would be SEEN.
    // VERIFY (CLib fork): TESObjectCELL::GetbhkWorld, bhkWorld::GetWorldScale, bhkPickData / PickObject,
    // bhkCollisionFilter::GetNewSystemGroup, COL_LAYER::kLOS.
    bool PointVisibleFromPlayer(RE::PlayerCharacter* player, RE::TESObjectCELL* cell, const RE::NiPoint3& point) {
        auto* world = cell ? cell->GetbhkWorld() : nullptr;

        if (!player || !world) {
            return true;  // can't tell: counts as visible, so the point is rejected
        }

        RE::NiPoint3 from = player->GetPosition();
        from.z += 120.0f;  // eyes

        RE::NiPoint3 to = point;
        to.z += 100.0f;  // a monster's chest/head

        const float scale = RE::bhkWorld::GetWorldScale();

        RE::bhkPickData pick;
        pick.rayInput.from = from * scale;
        pick.rayInput.to = to * scale;
        pick.rayInput.filterInfo.filter = (RE::bhkCollisionFilter::GetSingleton()->GetNewSystemGroup() << 16) |
                                          static_cast<std::uint32_t>(RE::COL_LAYER::kLOS);

        return !(world->PickObject(pick) && pick.rayOutput.HasHit());
    }

    bool LocationHasAnyKeyword(RE::BGSLocation* location, const std::vector<RE::BGSKeyword*>& keywords) {
        int depth = 0;

        for (auto* loc = location; loc && depth < 16; loc = loc->parentLoc, ++depth) {
            for (auto* keyword : keywords) {
                if (keyword && loc->HasKeyword(keyword)) {
                    return true;
                }
            }
        }

        return false;
    }

    // Counts as a "resident" for the NPC threshold: with no keyword list, every living actor; with a list, only those
    // with ANY of the keywords, on the ActorBase itself or on the Race (ex: ActorTypeNPC lives on the Race).
    bool ActorCountsAsResident(RE::Actor* actor, const std::vector<RE::BGSKeyword*>& keywords) {
        if (keywords.empty()) {
            return true;
        }

        auto* base = actor->GetActorBase();
        auto* race = actor->GetRace();

        for (auto* keyword : keywords) {
            if (FormUtils::FormHasKeyword(base, keyword) || FormUtils::FormHasKeyword(race, keyword)) {
                return true;
            }
        }

        return false;
    }

    // "Settled place" heuristic for mods that add villages without Location/keyword: counts living NPCs (only those
    // passing ActorCountsAsResident) and doors. Threshold 0 = that check disabled. The thresholds and the keyword
    // list come from [EcosystemSettings]. (ForEachReference: the callback takes a TESObjectREFR* and returns a
    // ForEachResult.)
    bool CellLooksSettled(RE::TESObjectCELL* cell, int actorThreshold, int doorThreshold,
                          const std::vector<RE::BGSKeyword*>& actorKeywords) {
        const bool checkActors = actorThreshold > 0;
        const bool checkDoors = doorThreshold > 0;

        if (!checkActors && !checkDoors) {
            return false;
        }

        int actors = 0;
        int doors = 0;

        auto reached = [&]() {
            return (checkActors && actors >= actorThreshold) || (checkDoors && doors >= doorThreshold);
        };

        cell->ForEachReference([&](RE::TESObjectREFR* refPtr) {
            if (!refPtr) {
                return RE::BSContainer::ForEachResult::kContinue;
            }

            auto& ref = *refPtr;

            if (auto* actor = ref.As<RE::Actor>()) {
                if (checkActors && !actor->IsDead() && !actor->IsPlayerRef() &&
                    ActorCountsAsResident(actor, actorKeywords)) {
                    ++actors;
                }
            } else if (checkDoors) {
                if (auto* base = ref.GetBaseObject(); base && base->Is(RE::FormType::Door)) {
                    ++doors;
                }
            }

            return reached() ? RE::BSContainer::ForEachResult::kStop : RE::BSContainer::ForEachResult::kContinue;
        });

        return reached();
    }

    // Height z at (x,y) if that point falls inside the navmesh triangle (barycentric interpolation on the XY plane).
    bool TriangleHeightAt(const RE::BSNavmesh& mesh, const RE::BSNavmeshTriangle& tri, float x, float y, float& outZ) {
        const auto vertexCount = mesh.vertices.size();

        for (auto index : tri.vertices) {
            if (index >= vertexCount) {
                return false;
            }
        }

        const auto& a = mesh.vertices[tri.vertices[0]].location;
        const auto& b = mesh.vertices[tri.vertices[1]].location;
        const auto& c = mesh.vertices[tri.vertices[2]].location;

        const float denominator = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);

        if (std::fabs(denominator) < 1e-6f) {
            return false;
        }

        const float l1 = ((b.y - c.y) * (x - c.x) + (c.x - b.x) * (y - c.y)) / denominator;
        const float l2 = ((c.y - a.y) * (x - c.x) + (a.x - c.x) * (y - c.y)) / denominator;
        const float l3 = 1.0f - l1 - l2;

        if (l1 < 0.0f || l2 < 0.0f || l3 < 0.0f) {
            return false;
        }

        outZ = l1 * a.z + l2 * b.z + l3 * c.z;

        return true;
    }

    // Validates/adjusts the spawn point: it must fall on a (non-deleted) NAVMESH triangle of the cell, near the
    // ground, and not be underwater. On success, pos.z becomes the navmesh height.
    //
    // An exterior cell's navmesh lives in the cell itself (TESObjectCELL::RUNTIME_DATA::navMeshes), so 'cell' must
    // be the cell containing pos (GetLoadedCellAt).
    bool FindGroundPoint(RE::TESObjectCELL* cell, RE::NiPoint3& pos) {
        constexpr float kMaxNavmeshOffsetFromLand = 150.0f;

        auto* tes = RE::TES::GetSingleton();

        if (!tes || !cell) {
            return false;
        }

        float landHeight = 0.0f;

        if (!tes->GetLandHeight(pos, landHeight)) {
            return false;
        }

        auto& runtime = cell->GetRuntimeData();

        if (!runtime.navMeshes) {
            return false;
        }

        bool found = false;
        float bestZ = 0.0f;
        float bestDelta = (std::numeric_limits<float>::max)();

        for (auto& navmesh : runtime.navMeshes->navMeshes) {
            if (!navmesh) {
                continue;
            }

            const RE::BSNavmesh& mesh = *navmesh;

            for (const auto& triangle : mesh.triangles) {
                if (triangle.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted)) {
                    continue;
                }

                float z = 0.0f;

                if (!TriangleHeightAt(mesh, triangle, pos.x, pos.y, z)) {
                    continue;
                }

                const float delta = std::fabs(z - landHeight);

                if (delta <= kMaxNavmeshOffsetFromLand && delta < bestDelta) {
                    bestDelta = delta;
                    bestZ = z;
                    found = true;
                }
            }
        }

        if (!found) {
            return false;
        }

        float waterHeight = 0.0f;

        if (cell->GetWaterHeight(pos, waterHeight) && waterHeight > bestZ) {
            return false;
        }

        pos.z = bestZ + 2.0f;

        return true;
    }


    // Like FindGroundPoint, but the height reference is 'referenceZ' (the origin ref's Z) instead of the landscape.
    // For navmesh far above/below the terrain (castles, bridges, interiors). Among several navmesh layers at the
    // same (x,y), picks the one closest to referenceZ, as long as it's within maxVerticalDelta.
    bool FindNavmeshPointNearZ(RE::TESObjectCELL* cell, RE::NiPoint3& pos, float referenceZ, float maxVerticalDelta) {
        if (!cell) {
            return false;
        }

        auto& runtime = cell->GetRuntimeData();

        if (!runtime.navMeshes) {
            return false;
        }

        bool found = false;
        float bestZ = 0.0f;
        float bestDelta = (std::numeric_limits<float>::max)();

        for (auto& navmesh : runtime.navMeshes->navMeshes) {
            if (!navmesh) {
                continue;
            }

            const RE::BSNavmesh& mesh = *navmesh;

            for (const auto& triangle : mesh.triangles) {
                if (triangle.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted)) {
                    continue;
                }

                float z = 0.0f;

                if (!TriangleHeightAt(mesh, triangle, pos.x, pos.y, z)) {
                    continue;
                }

                const float delta = std::fabs(z - referenceZ);

                if (delta <= maxVerticalDelta && delta < bestDelta) {
                    bestDelta = delta;
                    bestZ = z;
                    found = true;
                }
            }
        }

        if (!found) {
            return false;
        }

        float waterHeight = 0.0f;

        if (cell->GetWaterHeight(pos, waterHeight) && waterHeight > bestZ) {
            return false;
        }

        pos.z = bestZ + 2.0f;

        return true;
    }


    // Location= / ExcludeLocation=: is the cell's Location OR any parent (same climb as LocationHasAnyKeyword) one of
    // the list?
    bool LocationInList(RE::BGSLocation* location, const std::vector<RE::BGSLocation*>& list) {
        int depth = 0;

        for (auto* loc = location; loc && depth < 16; loc = loc->parentLoc, ++depth) {
            if (std::find(list.begin(), list.end(), loc) != list.end()) {
                return true;
            }
        }

        return false;
    }

    // HasHeight=: landscape height (Z) at (x,y).
    bool GetLandHeightAt(const RE::NiPoint3& pos, float& outHeight) {
        auto* tes = RE::TES::GetSingleton();

        return tes && tes->GetLandHeight(pos, outHeight);
    }

    // HasWater=: the cell has water if ANY point of a 5x5 grid inside it has water above the ground. Uses the same
    // two calls FindGroundPoint already uses (GetLandHeight + cell->GetWaterHeight). NOT yet confirmed: whether
    // GetWaterHeight covers rivers/lakes above sea level; the debug log in IsWaterCached shows how many samples
    // were wet.
    bool CellHasWater(RE::TESObjectCELL* cell, int& outWet, int& outSamples) {
        constexpr int kGrid = 5;
        constexpr float kCellSize = 4096.0f;

        outWet = 0;
        outSamples = 0;

        int cx = 0;
        int cy = 0;

        if (!GetCellCoords(cell, cx, cy)) {
            return false;
        }

        for (int i = 0; i < kGrid; ++i) {
            for (int j = 0; j < kGrid; ++j) {
                RE::NiPoint3 p{(static_cast<float>(cx) + (static_cast<float>(i) + 0.5f) / kGrid) * kCellSize,
                               (static_cast<float>(cy) + (static_cast<float>(j) + 0.5f) / kGrid) * kCellSize, 0.0f};

                float land = 0.0f;

                if (!GetLandHeightAt(p, land)) {
                    continue;
                }

                ++outSamples;

                p.z = land;

                float water = 0.0f;

                if (cell->GetWaterHeight(p, water) && water > land) {
                    ++outWet;
                }
            }
        }

        return outWet > 0;
    }

    // HasObject=/HasNotObject=: collects each form's FormID; a FormList is expanded (recursively, with a depth
    // limit).
    void CollectBaseIDs(RE::TESForm* form, std::unordered_set<RE::FormID>& out, int depth = 0) {
        if (!form || depth > 8) {
            return;
        }

        if (auto* list = form->As<RE::BGSListForm>()) {
            list->ForEachForm([&](RE::TESForm* entry) {
                CollectBaseIDs(entry, out, depth + 1);

                return RE::BSContainer::ForEachResult::kContinue;
            });

            return;
        }

        out.insert(form->GetFormID());
    }

    // Which of the 'watched' bases (bases any ecosystem uses in HasObject=/HasNotObject=) exist in the cell. Scans the
    // cell ONCE; the result is cached per cell in CellMatches.
    std::unordered_set<RE::FormID> ScanCellBases(RE::TESObjectCELL* cell,
                                                 const std::unordered_set<RE::FormID>& watched) {
        std::unordered_set<RE::FormID> present;

        if (watched.empty()) {
            return present;
        }

        cell->ForEachReference([&](RE::TESObjectREFR* refPtr) {
            if (!refPtr || refPtr->IsDisabled() || refPtr->IsDeleted()) {
                return RE::BSContainer::ForEachResult::kContinue;
            }

            if (auto* base = refPtr->GetBaseObject(); base && watched.contains(base->GetFormID())) {
                present.insert(base->GetFormID());
            }

            return present.size() >= watched.size() ? RE::BSContainer::ForEachResult::kStop
                                                    : RE::BSContainer::ForEachResult::kContinue;
        });

        return present;
    }

    RE::TESObjectCELL* GetLoadedCellAt(const RE::NiPoint3& pos) {
        auto* tes = RE::TES::GetSingleton();

        return tes ? tes->GetCell(pos) : nullptr;
    }

    // SpawnNearWater=: is there water at this point? Same criterion as CellHasWater (water above the ground).
    bool IsWaterAt(const RE::NiPoint3& pos) {
        auto* cell = GetLoadedCellAt(pos);

        if (!cell || !cell->IsExteriorCell()) {
            return false;
        }

        float land = 0.0f;

        if (!GetLandHeightAt(pos, land)) {
            return false;
        }

        RE::NiPoint3 probe = pos;
        probe.z = land;

        float water = 0.0f;

        return cell->GetWaterHeight(probe, water) && water > land;
    }

    // 2D distance to the nearest water, sampling rings of 8 directions every 256 units up to maxRadius. Infinite if
    // no water is found.
    float DistanceToWater(const RE::NiPoint3& pos, float maxRadius) {
        constexpr int kDirections = 8;
        constexpr float kStep = 256.0f;
        constexpr float kTwoPi = 6.2831853f;

        if (IsWaterAt(pos)) {
            return 0.0f;
        }

        for (float radius = kStep; radius <= maxRadius; radius += kStep) {
            for (int d = 0; d < kDirections; ++d) {
                const float angle = kTwoPi * static_cast<float>(d) / static_cast<float>(kDirections);

                RE::NiPoint3 sample{pos.x + std::cos(angle) * radius, pos.y + std::sin(angle) * radius, pos.z};

                if (IsWaterAt(sample)) {
                    return radius;
                }
            }
        }

        return std::numeric_limits<float>::infinity();
    }

    // HasNotObject=/SpawnAwayFrom=: position of each (watched base) ref in the cell. Scans the cell ONCE; cached per
    // cell in CellPositionsCached.
    std::unordered_map<RE::FormID, std::vector<RE::NiPoint3>> ScanCellPositions(
        RE::TESObjectCELL* cell, const std::unordered_set<RE::FormID>& watched) {
        std::unordered_map<RE::FormID, std::vector<RE::NiPoint3>> positions;

        if (watched.empty()) {
            return positions;
        }

        cell->ForEachReference([&](RE::TESObjectREFR* refPtr) {
            if (!refPtr || refPtr->IsDisabled() || refPtr->IsDeleted()) {
                return RE::BSContainer::ForEachResult::kContinue;
            }

            if (auto* base = refPtr->GetBaseObject(); base && watched.contains(base->GetFormID())) {
                positions[base->GetFormID()].push_back(refPtr->GetPosition());
            }

            return RE::BSContainer::ForEachResult::kContinue;
        });

        return positions;
    }

    RE::TESObjectREFR* PlaceAt(RE::TESObjectREFR* anchor, RE::TESBoundObject* base, const RE::NiPoint3& pos) {
        auto placed = anchor->PlaceObjectAtMe(base, false);

        if (!placed) {
            return nullptr;
        }

        placed->SetPosition(pos);

        return placed.get();
    }



    void Disable(RE::TESObjectREFR* ref) { ref->Disable(); }

    void MarkDeleted(RE::TESObjectREFR* ref) { ref->SetDelete(true); }
}

namespace {
    // =================================================================
    //  STATE
    // =================================================================

    // One monster of a Spawn= entry + its quantity range
    struct ResolvedMember {
        RE::TESBoundObject* base = nullptr;
        int minCount = 1;
        int maxCount = 1;
        std::string editorID;  // only for the log (empty for a specific monster requested by the quest)
    };

    // A resolved Spawn= entry: 1+ members (joined by '+') + the entry's weight
    struct ResolvedSpawn {
        std::vector<ResolvedMember> members;
        float weight = 1.0f;
    };

    // What ChooseSpawn() decided: the members to spawn (each with its own quantity range). Empty = no eligible
    // ecosystem.
    struct SpawnChoice {
        std::vector<ResolvedMember> members;
        std::string ecosystem;   // name of the [Ecosystem:] that was drawn (for the log)
        bool nearWater = false;  // SpawnNearWater= of the drawn ecosystem
        float chance = 100.0f;   // Chance= (0..100) of the drawn ecosystem
    };

    // Distance used when HasNotObject=/SpawnAwayFrom= comes without "(Distance)"
    constexpr float kDefaultAwayDistance = 1000.0f;

    // Largest distance considered (limits how many neighboring cells are scanned)
    constexpr float kMaxAwayDistance = 16384.0f;

    struct ResolvedAwayRule {
        std::unordered_set<RE::FormID> bases;  // FormList already expanded
        float distance = kDefaultAwayDistance;
    };

    struct ResolvedEcosystem {
        EcosystemConfig config;  // copy: the ConfigManager vector can be rebuilt

        RE::TESWorldSpace* worldspace = nullptr;
        std::vector<RE::TESRegion*> regions;
        std::vector<RE::BGSKeyword*> locationKeywords;
        std::vector<RE::BGSKeyword*> excludeKeywords;
        std::vector<RE::BGSLocation*> locations;
        std::vector<RE::BGSLocation*> excludeLocations;
        std::vector<RE::BGSEncounterZone*> encounterZones;
        std::vector<RE::BGSEncounterZone*> excludeEncounterZones;
        std::vector<std::uint16_t> holdIds;         // ids of the [Hold:] sections named by Hold=
        std::unordered_set<RE::FormID> hasObjects;  // bases (FormList already expanded)
        std::vector<ResolvedAwayRule> awayRules;    // HasNotObject= / SpawnAwayFrom=
        std::vector<ResolvedSpawn> spawns;
    };

    struct SpawnRequest {
        std::int32_t id = 0;
        RE::FormID owner = 0;
        RE::FormID spawnBase = 0;
        std::string ecosystem;
        double expiryGameDays = 0.0;  // 0 = no timeout

        // How many of the specific monster (spawnBase); 0 = not applicable (ecosystem pool)
        int count = 0;
    };

    // Papyrus (Request/Cancel) and the Scheduler task (Tick) can run on different threads: this mutex protects
    // g_ecosystems, g_requests and the caches below. Never held during SendEvent or PlaceObjectAtMe.
    std::mutex g_mutex;

    std::vector<ResolvedEcosystem> g_ecosystems;

    // [EcosystemSettings] ActorKeyword= already resolved (empty = every living actor counts)
    std::vector<RE::BGSKeyword*> g_actorKeywords;
    std::vector<SpawnRequest> g_requests;
    std::unordered_map<RE::FormID, bool> g_settledCache;

    // HasWater= (per cell) and HasObject=/HasNotObject= (per cell: which "watched" bases exist in it). g_watchedBases
    // = union of the bases of every ecosystem; only those are stored in the cell cache.
    std::unordered_map<RE::FormID, bool> g_waterCache;
    std::unordered_map<RE::FormID, std::unordered_set<RE::FormID>> g_cellBasesCache;
    std::unordered_set<RE::FormID> g_watchedBases;

    // HasNotObject=/SpawnAwayFrom=: world positions of the "watched" objects per cell. g_awayBases = union of the
    // bases of every rule; only those enter the cache.
    std::unordered_map<RE::FormID, std::unordered_map<RE::FormID, std::vector<RE::NiPoint3>>> g_cellPositionsCache;
    std::unordered_set<RE::FormID> g_awayBases;

    // Precompiled [Hold:]: (worldspace, cellX, cellY) -> hold id (1..N). Built in ResolveConfig, read-only afterwards.
    // worldspace 0 = a hold without Worldspace= (valid in any).
    std::unordered_map<std::uint64_t, std::uint16_t> g_holdGrid;
    std::int32_t g_nextRequestID = 1;

    // Copy of the hold tables for IsInAnyHold(): own lock, so callers outside the ecosystem code never touch g_mutex.
    // Published as a whole by ResolveConfig(); readers keep the pointer they took.
    struct HoldTable {
        std::unordered_map<std::uint64_t, std::uint16_t> grid;
        std::vector<std::pair<std::string, std::uint16_t>> ids;  // [Hold:] name -> id
    };

    std::shared_mutex g_holdTableMutex;
    std::shared_ptr<const HoldTable> g_holdTable;

    // Only touched on the main thread (Tick / Save / Load)
    std::vector<RE::FormID> g_ambient;
    std::chrono::steady_clock::time_point g_lastAmbientAttempt{};

    // Interior ambient: real refs saved with the game. They stay in the cell for InteriorPersistHours of game time,
    // whether or not the player is there. Kept apart from g_ambient (exterior cap/cleanup).
    struct InteriorRecord {
        double spawnDay = 0.0;  // game days when the batch was spawned
        std::vector<RE::FormID> actors;
    };

    std::unordered_map<RE::FormID, InteriorRecord> g_interiorRecords;  // cell FormID -> batch

    // Tick() (Scheduler) and the cell-load event can run on different threads. Lock order: g_runMutex, then g_mutex.
    std::mutex g_runMutex;

    // Two-phase actor removal (see QueueRemoval/ProcessPendingRemovals): Disable() now; SetDelete(true) only after the
    // actor has left processing (3D unloaded). Deleting an actor still alive in engine processing leaves the
    // MovementControllerNPC pointing at an already-freed Character: exactly the 2026-10-07 crash (Character with
    // kDeleted, FormID 0, no ParentCell). Only the main thread touches this.
    struct PendingRemoval {
        RE::FormID id = 0;
        std::chrono::steady_clock::time_point since{};
    };

    std::vector<PendingRemoval> g_pendingRemovals;

    constexpr auto kRemovalMinDelay = std::chrono::seconds(5);
    constexpr auto kRemovalGiveUp = std::chrono::seconds(90);

    bool g_installed = false;

    constexpr auto kTickInterval = std::chrono::milliseconds(1000);
    constexpr int kRequestAttemptsPerTick = 8;
    constexpr int kAmbientAttemptsPerTick = 4;
    constexpr int kMaxRequestsPerTick = 3;

    // Quest requests made INSIDE an interior: navmesh points more than this above/below the player are ignored.
    constexpr float kInteriorMaxVerticalDelta = 400.0f;

    // =================================================================
    //  UTILITIES
    // =================================================================

    std::mt19937& Rng() {
        static thread_local std::mt19937 rng{std::random_device{}()};
        return rng;
    }

    float RandomRange(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(Rng()); }

    int RandomInt(int lo, int hi) { return std::uniform_int_distribution<int>(lo, (std::max)(lo, hi))(Rng()); }

    float S(const NumericValue& value) { return ConfigUtils::GetNumericValue(value); }

    std::size_t PickWeighted(const std::vector<float>& weights) {
        float total = 0.0f;

        for (float w : weights) {
            total += (std::max)(w, 0.0f);
        }

        if (total <= 0.0f) {
            return std::uniform_int_distribution<std::size_t>(0, weights.size() - 1)(Rng());
        }

        float roll = RandomRange(0.0f, total);

        for (std::size_t i = 0; i < weights.size(); ++i) {
            roll -= (std::max)(weights[i], 0.0f);

            if (roll <= 0.0f) {
                return i;
            }
        }

        return weights.size() - 1;
    }

    // "Type:Name" arrives here as just Name: an EditorID or "Plugin.esp|0xFORMID" (FormUtils::LookupRef resolves both;
    // the second is the only way for forms without a runtime EditorID, like many vanilla Regions/Locations).
    template <class T>
    T* ResolveForm(const std::string& token) {
        return FormUtils::LookupRef<T>(token);
    }

    template <class T>
    void ResolveList(const std::vector<std::string>& names, std::vector<T*>& out, const std::string& ecosystem,
                     const char* field, std::size_t& unresolved) {
        for (const auto& name : names) {
            if (auto* form = ResolveForm<T>(name)) {
                out.push_back(form);
            } else {
                ++unresolved;
                ConfigLog::Get()->warn("Ecosystem '{}': {}='{}' did not resolve to any form", ecosystem, field, name);
            }
        }
    }

    double CurrentGameDays() {
        auto* calendar = RE::Calendar::GetSingleton();

        return calendar ? static_cast<double>(calendar->GetCurrentGameTime()) : 0.0;
    }

    // Hour of day (0-24): the fractional part of game time, in hours
    float CurrentGameHour() {
        const double days = CurrentGameDays();

        return static_cast<float>((days - std::floor(days)) * 24.0);
    }

    // Hour=Start,End: Start inclusive, End exclusive. Start > End wraps midnight (18,4 = 18h to 4h); Start == End =
    // all day.
    bool HourInRange(float hour, float start, float end) {
        if (start == end) {
            return true;
        }

        if (start < end) {
            return hour >= start && hour < end;
        }

        return hour >= start || hour < end;
    }

    // =================================================================
    //  PAPYRUS EVENTS (same pattern as CombatManager::DispatchToPapyrus)
    // =================================================================

    bool GetOwnerHandle(RE::FormID ownerID, RE::VMHandle& outHandle) {
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();

        if (!vm) {
            return false;
        }

        auto* policy = vm->GetObjectHandlePolicy();
        auto* form = RE::TESForm::LookupByID(ownerID);

        if (!policy || !form) {
            return false;
        }

        outHandle = policy->GetHandleForObject(form->GetFormType(), form);

        return outHandle != 0;
    }

    void SendSpawned(RE::FormID ownerID, std::int32_t requestID, RE::TESObjectREFR* spawned) {
        RE::VMHandle handle = 0;

        if (!GetOwnerHandle(ownerID, handle)) {
            return;
        }

        static RE::BSFixedString kEvent("OnEcosystemSpawn");

        auto args =
            RE::MakeFunctionArguments(static_cast<std::int32_t>(requestID), static_cast<RE::TESObjectREFR*>(spawned));

        RE::BSScript::Internal::VirtualMachine::GetSingleton()->SendEvent(handle, kEvent, args);
    }

    void SendFailed(RE::FormID ownerID, std::int32_t requestID, const char* reason) {
        RE::VMHandle handle = 0;

        if (!GetOwnerHandle(ownerID, handle)) {
            return;
        }

        static RE::BSFixedString kEvent("OnEcosystemRequestFailed");

        auto args = RE::MakeFunctionArguments(static_cast<std::int32_t>(requestID), RE::BSFixedString(reason));

        RE::BSScript::Internal::VirtualMachine::GetSingleton()->SendEvent(handle, kEvent, args);
    }

        // =================================================================
    //  PROFILING (debug aid): set kProfiling to false to compile it out
    // =================================================================
    constexpr bool kProfiling = true;
    constexpr double kSlowMs = 3.0;  // a single measurement above this is logged on its own
    constexpr std::chrono::seconds kPerfReportEvery{60};

    namespace Perf {
        enum Phase : std::size_t {
            PickPoint,
            LockWait,
            ChooseSpawnHeld,
            FindGround,
            NearWater,
            GroupExtras,
            PlaceActor,
            WholeAttempt,
            FactSettled,
            FactWater,
            FactBases,
            FactPositions,
            TickTotal,
            PhaseCount
        };

        constexpr std::array<const char*, PhaseCount> kNames{
            "PickPoint",        "LockWait(g_mutex)",    "ChooseSpawn(held)",   "FindGroundPoint",    "SpawnNearWater",
            "GroupExtras",      "PlaceActor",           "AttemptSpawn(total)", "Fact:Settled(miss)", "Fact:Water(miss)",
            "Fact:Bases(miss)", "Fact:Positions(miss)", "Tick(total)"};

        struct Stat {
            std::uint64_t count = 0;
            double totalMs = 0.0;
            double maxMs = 0.0;
        };

        std::mutex g_statsMutex;
        std::array<Stat, PhaseCount> g_stats{};
        auto g_lastReport = std::chrono::steady_clock::now();

        double MsSince(std::chrono::steady_clock::time_point start) {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }

        void Record(Phase phase, double ms, std::uint32_t id = 0) {
            if constexpr (kProfiling) {
                std::scoped_lock lock(g_statsMutex);

                auto& stat = g_stats[phase];

                ++stat.count;
                stat.totalMs += ms;
                stat.maxMs = (std::max)(stat.maxMs, ms);

                if (ms >= kSlowMs) {
                    if (id != 0) {
                        logger::info("Ecosystem perf: SLOW {} {:.2f} ms (cell {:08X})", kNames[phase], ms, id);
                    } else {
                        logger::info("Ecosystem perf: SLOW {} {:.2f} ms", kNames[phase], ms);
                    }
                }

                const auto now = std::chrono::steady_clock::now();

                if (now - g_lastReport >= kPerfReportEvery) {
                    for (std::size_t i = 0; i < PhaseCount; ++i) {
                        auto& s = g_stats[i];

                        if (s.count == 0) {
                            continue;
                        }

                        logger::info("Ecosystem perf [{}s] {}: n={} avg={:.3f} ms max={:.2f} ms total={:.1f} ms",
                                     kPerfReportEvery.count(), kNames[i], s.count,
                                     s.totalMs / static_cast<double>(s.count), s.maxMs, s.totalMs);

                        s = {};
                    }

                    g_lastReport = now;
                }
            }
        }

        class Scope {
        public:
            explicit Scope(Phase phase, std::uint32_t id = 0)
                : phase_(phase), id_(id), start_(std::chrono::steady_clock::now()) {}

            ~Scope() { Record(phase_, MsSince(start_), id_); }

            Scope(const Scope&) = delete;
            Scope& operator=(const Scope&) = delete;

        private:
            Phase phase_;
            std::uint32_t id_;
            std::chrono::steady_clock::time_point start_;
        };
    }

    // FindGroundPoint scans every triangle of the cell's navmeshes: measured at every call site.
    bool TimedFindGroundPoint(RE::TESObjectCELL* cell, RE::NiPoint3& pos) {
        Perf::Scope scope(Perf::FindGround, cell ? cell->GetFormID() : 0);

        return Engine::FindGroundPoint(cell, pos);
    }

    // =================================================================
    //  MATCHING (steps 1 and 2)
    // =================================================================

    // Call with g_mutex already locked
    bool IsSettledCached(RE::TESObjectCELL* cell) {
        const RE::FormID key = cell->GetFormID();

        if (auto it = g_settledCache.find(key); it != g_settledCache.end()) {
            return it->second;
        }

        IsSettledCached:
        Perf::Scope scope(Perf::FactSettled, key);

        const auto& settings = SettingsManager::GetEcosystemSettings();

        const bool settled = Engine::CellLooksSettled(cell, static_cast<int>(S(settings.actorThreshold)),
                                                      static_cast<int>(S(settings.doorThreshold)), g_actorKeywords);

        g_settledCache[key] = settled;

        return settled;
    }

    // Call with g_mutex already locked
    bool IsWaterCached(RE::TESObjectCELL* cell) {
        const RE::FormID key = cell->GetFormID();

        if (auto it = g_waterCache.find(key); it != g_waterCache.end()) {
            return it->second;
        }

        IsWaterCached:
        Perf::Scope scope(Perf::FactWater, key);

        int wet = 0;
        int samples = 0;

        const bool hasWater = Engine::CellHasWater(cell, wet, samples);

        logger::debug("Ecosystem water probe: cell {:08X} -> {} ({} of {} samples wet)", key, hasWater, wet, samples);

        g_waterCache[key] = hasWater;

        return hasWater;
    }

    // Call with g_mutex already locked
    const std::unordered_set<RE::FormID>& CellBasesCached(RE::TESObjectCELL* cell) {
        const RE::FormID key = cell->GetFormID();

        if (auto it = g_cellBasesCache.find(key); it != g_cellBasesCache.end()) {
            return it->second;
        }

        CellBasesCached:
        Perf::Scope scope(Perf::FactBases, key);

        return g_cellBasesCache.emplace(key, Engine::ScanCellBases(cell, g_watchedBases)).first->second;
    }

    // Call with g_mutex already locked
    const std::unordered_map<RE::FormID, std::vector<RE::NiPoint3>>& CellPositionsCached(RE::TESObjectCELL* cell) {
        const RE::FormID key = cell->GetFormID();

        if (auto it = g_cellPositionsCache.find(key); it != g_cellPositionsCache.end()) {
            return it->second;
        }

        CellPositionsCached:
        Perf::Scope scope(Perf::FactPositions, key);

        return g_cellPositionsCache.emplace(key, Engine::ScanCellPositions(cell, g_awayBases)).first->second;
    }

    // HasNotObject=/SpawnAwayFrom=: is the point LESS than 'distance' (2D) from any object of any rule? Scans the cells
    // around the point (those the circle of radius 'distance' touches), not just the point's own: an object in the
    // neighboring cell, right at the border, also counts. An unloaded neighboring cell can't be queried and is
    // ignored.
    // Call with g_mutex already locked.
    bool NearAnyRuleObject(const ResolvedEcosystem& eco, const RE::NiPoint3& pos) {
        constexpr float kCellSize = 4096.0f;

        for (const auto& rule : eco.awayRules) {
            const float distance = (std::min)(rule.distance, kMaxAwayDistance);
            const float distanceSq = distance * distance;

            const int cx0 = static_cast<int>(std::floor((pos.x - distance) / kCellSize));
            const int cx1 = static_cast<int>(std::floor((pos.x + distance) / kCellSize));
            const int cy0 = static_cast<int>(std::floor((pos.y - distance) / kCellSize));
            const int cy1 = static_cast<int>(std::floor((pos.y + distance) / kCellSize));

            for (int cy = cy0; cy <= cy1; ++cy) {
                for (int cx = cx0; cx <= cx1; ++cx) {
                    const RE::NiPoint3 center{(static_cast<float>(cx) + 0.5f) * kCellSize,
                                              (static_cast<float>(cy) + 0.5f) * kCellSize, pos.z};

                    auto* neighbor = Engine::GetLoadedCellAt(center);

                    if (!neighbor) {
                        continue;
                    }

                    const auto& positions = CellPositionsCached(neighbor);

                    for (const auto base : rule.bases) {
                        auto it = positions.find(base);

                        if (it == positions.end()) {
                            continue;
                        }

                        for (const auto& objectPos : it->second) {
                            const float dx = objectPos.x - pos.x;
                            const float dy = objectPos.y - pos.y;

                            if (dx * dx + dy * dy < distanceSq) {
                                return true;
                            }
                        }
                    }
                }
            }
        }

        return false;
    }

    std::uint64_t HoldKey(RE::FormID ws, int x, int y) {
        return (static_cast<std::uint64_t>(ws) << 32) |
               (static_cast<std::uint64_t>(static_cast<std::uint16_t>(x + 32768)) << 16) |
               static_cast<std::uint64_t>(static_cast<std::uint16_t>(y + 32768));
    }

    // Call with g_mutex already locked. 0 = the cell belongs to no hold.
    std::uint16_t HoldIdAt(RE::FormID ws, int x, int y) {
        if (auto it = g_holdGrid.find(HoldKey(ws, x, y)); it != g_holdGrid.end()) {
            return it->second;
        }

        if (ws != 0) {
            if (auto it = g_holdGrid.find(HoldKey(0, x, y)); it != g_holdGrid.end()) {
                return it->second;
            }
        }

        return 0;
    }

    std::uint16_t HoldIdIn(const HoldTable& table, RE::FormID ws, int x, int y) {
        if (auto it = table.grid.find(HoldKey(ws, x, y)); it != table.grid.end()) {
            return it->second;
        }

        if (ws != 0) {
            if (auto it = table.grid.find(HoldKey(0, x, y)); it != table.grid.end()) {
                return it->second;
            }
        }

        return 0;
    }

        // Filters that only exist in the exterior: in an interior they can never pass.
    bool UsesExteriorOnlyFilters(const EcosystemConfig& c) {
        return !c.worldspace.empty() || c.hasX || c.hasY || !c.regions.empty() || !c.holds.empty() || c.hasHeight ||
               !c.excludeCoordinates.empty() || c.hasWaterFilter || c.spawnNearWater;
    }

    bool EncounterZoneOk(const ResolvedEcosystem& eco, RE::TESObjectCELL* cell) {
        if (eco.encounterZones.empty() && eco.excludeEncounterZones.empty()) {
            return true;
        }

        auto* zone = Engine::GetCellEncounterZone(cell);

        if (!eco.encounterZones.empty() && (!zone || std::find(eco.encounterZones.begin(), eco.encounterZones.end(),
                                                               zone) == eco.encounterZones.end())) {
            return false;
        }

        return !zone || std::find(eco.excludeEncounterZones.begin(), eco.excludeEncounterZones.end(), zone) ==
                            eco.excludeEncounterZones.end();
    }

    // HasNotObject=/SpawnAwayFrom= inside ONE cell (an interior has no neighboring cells to scan).
    // Call with g_mutex already locked.
    bool NearAnyRuleObjectInCell(const ResolvedEcosystem& eco, RE::TESObjectCELL* cell, const RE::NiPoint3& pos) {
        const auto& positions = CellPositionsCached(cell);

        for (const auto& rule : eco.awayRules) {
            const float distance = (std::min)(rule.distance, kMaxAwayDistance);
            const float distanceSq = distance * distance;

            for (const auto base : rule.bases) {
                auto it = positions.find(base);

                if (it == positions.end()) {
                    continue;
                }

                for (const auto& objectPos : it->second) {
                    const float dx = objectPos.x - pos.x;
                    const float dy = objectPos.y - pos.y;

                    if (dx * dx + dy * dy < distanceSq) {
                        return true;
                    }
                }
            }
        }

        return false;
    }

    // Interior counterpart of CellMatches. Call with g_mutex already locked.
    bool InteriorCellMatches(const ResolvedEcosystem& eco, RE::TESObjectCELL* cell, const RE::NiPoint3& pos) {
        const auto& c = eco.config;

        if (UsesExteriorOnlyFilters(c)) {
            return false;
        }

        if (c.hasHour && !HourInRange(CurrentGameHour(), c.hourStart, c.hourEnd)) {
            return false;
        }

        auto* location = Engine::GetCellLocation(cell);

        if (!eco.locationKeywords.empty() &&
            (!location || !Engine::LocationHasAnyKeyword(location, eco.locationKeywords))) {
            return false;
        }

        if (!eco.locations.empty() && (!location || !Engine::LocationInList(location, eco.locations))) {
            return false;
        }

        if (location && !eco.excludeKeywords.empty() && Engine::LocationHasAnyKeyword(location, eco.excludeKeywords)) {
            return false;
        }

        if (location && !eco.excludeLocations.empty() && Engine::LocationInList(location, eco.excludeLocations)) {
            return false;
        }

        if (!EncounterZoneOk(eco, cell)) {
            return false;
        }

        if (!eco.hasObjects.empty()) {
            const auto& present = CellBasesCached(cell);

            if (std::none_of(eco.hasObjects.begin(), eco.hasObjects.end(),
                             [&](RE::FormID id) { return present.contains(id); })) {
                return false;
            }
        }

        if (!eco.awayRules.empty() && NearAnyRuleObjectInCell(eco, cell, pos)) {
            return false;
        }

        // No IsSettledCached(): the author picks the interiors with Location=/EncounterZone=.
        return true;
    }

    // Call with g_mutex already locked
    bool CellMatches(const ResolvedEcosystem& eco, RE::TESObjectCELL* cell, RE::TESWorldSpace* ws,
                     const RE::NiPoint3& pos) {
        if (!cell) {
            return false;
        }

        const bool interior = cell->IsInteriorCell();
        const auto place = eco.config.place;

        if ((interior && place == EcosystemPlace::Exterior) || (!interior && place == EcosystemPlace::Interior)) {
            return false;
        }

        if (interior) {
            return InteriorCellMatches(eco, cell, pos);
        }

        if (!cell->IsExteriorCell()) {
            return false;
        }

        if (eco.worldspace && eco.worldspace != ws) {
            return false;
        }

        const auto& c = eco.config;

        // Hour=: O(1), before anything that touches the cell
        if (c.hasHour && !HourInRange(CurrentGameHour(), c.hourStart, c.hourEnd)) {
            return false;
        }

        // ---- Step 1: area ----

        if (c.hasX || c.hasY) {
            int cx = 0;
            int cy = 0;

            if (!Engine::GetCellCoords(cell, cx, cy)) {
                return false;
            }

            if (c.hasX && (cx < c.xMin || cx > c.xMax)) {
                return false;
            }

            if (c.hasY && (cy < c.yMin || cy > c.yMax)) {
                return false;
            }
        }

        // ExcludeCoordinates=: is the point's cell in one of the excluded blocks?
        if (!c.excludeCoordinates.empty()) {
            int excludedX = 0;
            int excludedY = 0;

            if (Engine::GetCellCoords(cell, excludedX, excludedY)) {
                for (const auto& rect : c.excludeCoordinates) {
                    if (excludedX >= rect.xMin && excludedX <= rect.xMax && excludedY >= rect.yMin &&
                        excludedY <= rect.yMax) {
                        return false;
                    }
                }
            }
        }

        // Hold=: O(1) lookup in the precompiled table
        if (!eco.holdIds.empty()) {
            int cx = 0;
            int cy = 0;

            if (!Engine::GetCellCoords(cell, cx, cy)) {
                return false;
            }

            const auto holdId = HoldIdAt(ws ? ws->GetFormID() : 0, cx, cy);

            if (holdId == 0 || std::find(eco.holdIds.begin(), eco.holdIds.end(), holdId) == eco.holdIds.end()) {
                return false;
            }
        }

        if (!eco.regions.empty() && !Engine::PointInAnyRegion(pos, ws, eco.regions)) {
            return false;
        }

        // HasHeight=: landscape height AT the candidate point (cheap)
        if (c.hasHeight) {
            float landHeight = 0.0f;

            if (!Engine::GetLandHeightAt(pos, landHeight) || landHeight < static_cast<float>(c.heightMin) ||
                landHeight > static_cast<float>(c.heightMax)) {
                return false;
            }
        }

        auto* location = Engine::GetCellLocation(cell);

        if (!eco.locationKeywords.empty()) {
            if (!location || !Engine::LocationHasAnyKeyword(location, eco.locationKeywords)) {
                return false;
            }
        }

        // Location= climbs the parent chain: a cell with no Location doesn't pass
        if (!eco.locations.empty()) {
            if (!location || !Engine::LocationInList(location, eco.locations)) {
                return false;
            }
        }

        // ---- Step 2: kind of place ----

        if (location && !eco.excludeKeywords.empty() && Engine::LocationHasAnyKeyword(location, eco.excludeKeywords)) {
            return false;
        }

        if (location && !eco.excludeLocations.empty() && Engine::LocationInList(location, eco.excludeLocations)) {
            return false;
        }

        if (!EncounterZoneOk(eco, cell)) {
            return false;
        }

        // HasWater= (cached per cell)
        if (c.hasWaterFilter && IsWaterCached(cell) != c.hasWater) {
            return false;
        }

        // HasObject= (cached per cell)
        if (!eco.hasObjects.empty()) {
            const auto& present = CellBasesCached(cell);

            if (std::none_of(eco.hasObjects.begin(), eco.hasObjects.end(),
                             [&](RE::FormID id) { return present.contains(id); })) {
                return false;
            }
        }

        // HasNotObject= / SpawnAwayFrom=: distance to the object, from the candidate POINT
        if (!eco.awayRules.empty() && NearAnyRuleObject(eco, pos)) {
            return false;
        }

        if (IsSettledCached(cell)) {
            return false;
        }

        return true;
    }

    // Chooses what to spawn in 'cell', or nullptr if no eligible ecosystem matches. onlyName != nullptr -> on-demand
    // mode (only that ecosystem, Mode != Ambient); otherwise ambient mode (Mode != OnDemand). forcedBase overrides the
    // ecosystem's Spawn=.
    SpawnChoice ChooseSpawn(RE::TESObjectCELL* cell, RE::TESWorldSpace* ws, const RE::NiPoint3& pos,
                            const std::string* onlyName, RE::TESBoundObject* forcedBase, int forcedCount) {
        const auto lockStart = std::chrono::steady_clock::now();
        std::scoped_lock lock(g_mutex);
        Perf::Record(Perf::LockWait, Perf::MsSince(lockStart));
        Perf::Scope held(Perf::ChooseSpawnHeld);

        std::vector<const ResolvedEcosystem*> matches;

        for (const auto& eco : g_ecosystems) {
            if (onlyName) {
                if (eco.config.name != *onlyName || eco.config.mode == EcosystemMode::Ambient) {
                    continue;
                }
            } else if (eco.config.mode == EcosystemMode::OnDemand) {
                continue;
            }

            if (CellMatches(eco, cell, ws, pos)) {
                matches.push_back(&eco);
            }
        }

        if (matches.empty()) {
            return {};
        }

        std::vector<float> ecoWeights;

        for (const auto* eco : matches) {
            ecoWeights.push_back(S(eco->config.weight));
        }

        const auto* chosen = matches[PickWeighted(ecoWeights)];

        if (matches.size() > 1) {
            std::string names;

            for (const auto* eco : matches) {
                names += (names.empty() ? "'" : ", '") + eco->config.name + "'";
            }

            logger::debug("Ecosystem: {} ecosystem(s) matched ({}), drew '{}'", matches.size(), names,
                          chosen->config.name);
        }

        // A specific monster requested by the quest: the quantity comes from the request (forcedCount), not from Spawn=,
        // which only applies when the monster comes from the ecosystem's pool.
        if (forcedBase) {
            SpawnChoice forced;

            forced.ecosystem = chosen->config.name;
            forced.nearWater = chosen->config.spawnNearWater;
            forced.chance = std::clamp(S(chosen->config.chance), 0.0f, 100.0f);

            const int count = (std::max)(forcedCount, 1);

            forced.members.push_back({forcedBase, count, count});

            return forced;
        }

        if (chosen->spawns.empty()) {
            return {};
        }

        std::vector<float> spawnWeights;

        for (const auto& spawn : chosen->spawns) {
            spawnWeights.push_back(spawn.weight);
        }

        SpawnChoice picked;

        picked.ecosystem = chosen->config.name;
        picked.nearWater = chosen->config.spawnNearWater;
        picked.chance = std::clamp(S(chosen->config.chance), 0.0f, 100.0f);
        picked.members = chosen->spawns[PickWeighted(spawnWeights)].members;

        return picked;
    }

    // Does the point respect this ecosystem's ExcludeCoordinates= and HasNotObject=/SpawnAwayFrom=? (extra group members)
    bool PointFarFromRules(const std::string& ecosystem, const RE::NiPoint3& pos,
                           RE::TESObjectCELL* interiorCell = nullptr) {
        std::scoped_lock lock(g_mutex);

        for (const auto& eco : g_ecosystems) {
            if (eco.config.name == ecosystem) {
                const int cellX = static_cast<int>(std::floor(pos.x / 4096.0f));
                const int cellY = static_cast<int>(std::floor(pos.y / 4096.0f));

                for (const auto& rect : eco.config.excludeCoordinates) {
                    if (cellX >= rect.xMin && cellX <= rect.xMax && cellY >= rect.yMin && cellY <= rect.yMax) {
                        return false;
                    }
                }

                if (interiorCell) {
                    return eco.awayRules.empty() || !NearAnyRuleObjectInCell(eco, interiorCell, pos);
                }

                return eco.awayRules.empty() || !NearAnyRuleObject(eco, pos);
            }
        }

        return true;
    }

    // Does the ecosystem (by name) match at this point? (SpawnNearWater= looking for candidates)
    bool EcosystemMatchesAt(const std::string& ecosystem, RE::TESObjectCELL* cell, RE::TESWorldSpace* ws,
                            const RE::NiPoint3& pos) {
        std::scoped_lock lock(g_mutex);

        for (const auto& eco : g_ecosystems) {
            if (eco.config.name == ecosystem) {
                return CellMatches(eco, cell, ws, pos);
            }
        }

        return false;
    }

    // =================================================================
    //  SPAWN POINT
    // =================================================================

        // Interior: picks a random navmesh point of 'cell' whose 2D distance to the player is in [minDist, maxDist] and
    // whose
    // height is within kInteriorMaxVerticalDelta of the player (random triangle, random point inside it).
    bool PickInteriorCandidate(RE::PlayerCharacter* player, RE::TESObjectCELL* cell, float minDist, float maxDist,
                               float maxVerticalDelta, RE::NiPoint3& outPos) {
        Perf::Scope scope(Perf::PickPoint);
        auto& runtime = cell->GetRuntimeData();

        if (!runtime.navMeshes) {
            return false;
        }

        const auto origin = player->GetPosition();

        int seen = 0;
        RE::NiPoint3 a, b, c;

        for (auto& navmesh : runtime.navMeshes->navMeshes) {
            if (!navmesh) {
                continue;
            }

            const RE::BSNavmesh& mesh = *navmesh;
            const auto vertexCount = mesh.vertices.size();

            for (const auto& triangle : mesh.triangles) {
                if (triangle.triangleFlags.any(RE::BSNavmeshTriangle::TriangleFlag::kDeleted)) {
                    continue;
                }

                if (triangle.vertices[0] >= vertexCount || triangle.vertices[1] >= vertexCount ||
                    triangle.vertices[2] >= vertexCount) {
                    continue;
                }

                const auto& va = mesh.vertices[triangle.vertices[0]].location;
                const auto& vb = mesh.vertices[triangle.vertices[1]].location;
                const auto& vc = mesh.vertices[triangle.vertices[2]].location;

                const float cx = (va.x + vb.x + vc.x) / 3.0f;
                const float cy = (va.y + vb.y + vc.y) / 3.0f;
                const float cz = (va.z + vb.z + vc.z) / 3.0f;

                const float dist = std::sqrt((cx - origin.x) * (cx - origin.x) + (cy - origin.y) * (cy - origin.y));

                if (dist < minDist || dist > maxDist || std::fabs(cz - origin.z) > maxVerticalDelta) {
                    continue;
                }

                // Reservoir sampling: every eligible triangle ends up with the same chance
                ++seen;

                if (RandomInt(1, seen) == 1) {
                    a = va;
                    b = vb;
                    c = vc;
                }
            }
        }

        if (seen == 0) {
            return false;
        }

        float u = RandomRange(0.0f, 1.0f);
        float v = RandomRange(0.0f, 1.0f);

        if (u + v > 1.0f) {
            u = 1.0f - u;
            v = 1.0f - v;
        }

        outPos = a + (b - a) * u + (c - a) * v;
        outPos.z += 2.0f;

        return true;
    }

    // Draws a point on a ring around the player, in the LOADED cell containing it (loaded cells only: that's why no
    // cell-load sink is needed, the candidate is born in a valid cell). Rejects points in front of the player
    // (approximated by the player's yaw).
    bool PickCandidate(RE::PlayerCharacter* player, float minDist, float maxDist, RE::NiPoint3& outPos,
                       RE::TESObjectCELL*& outCell) {
        Perf::Scope scope(Perf::PickPoint);
        const float angle = RandomRange(0.0f, 6.2831853f);
        const float dist = RandomRange(minDist, (std::max)(minDist, maxDist));

        const float dirX = std::cos(angle);
        const float dirY = std::sin(angle);

        // Skyrim: yaw 0 = north (+Y), grows clockwise -> front = (sin, cos)
        const float yaw = player->GetAngleZ();
        const float forwardDot = dirX * std::sin(yaw) + dirY * std::cos(yaw);

        constexpr float kInViewDot = 0.34f;  // ~ +-70 degrees in front of the player

        if (forwardDot > kInViewDot) {
            return false;
        }

        RE::NiPoint3 pos = player->GetPosition();

        pos.x += dirX * dist;
        pos.y += dirY * dist;

        auto* cell = Engine::GetLoadedCellAt(pos);

        if (!cell) {
            return false;
        }

        outPos = pos;
        outCell = cell;

        return true;
    }

    // Creates ONE monster at pos (already validated by FindGroundPoint) and checks it ended up in the expected cell:
    // see the warning below.
    RE::TESObjectREFR* SpawnOne(RE::PlayerCharacter* player, const ResolvedMember& member, const std::string& ecosystem,
                                const RE::NiPoint3& pos, RE::TESObjectCELL* cell) {
        Perf::Scope scope(Perf::PlaceActor);
        auto* base = member.base;
        auto* spawned = Engine::PlaceAt(player, base, pos);

        if (!spawned) {
            logger::warn("Ecosystem '{}': failed to place {} [{:08X}]", ecosystem,
                         member.editorID.empty() ? "<specific monster>" : member.editorID, base->GetFormID());

            return nullptr;
        }

        if (spawned->GetParentCell() != cell) {
            logger::warn(
                "Ecosystem '{}': spawned {:08X} at the player's cell {:08X}, but the point belongs to cell {:08X} "
                "(SetPosition across cells?)",
                ecosystem, spawned->GetFormID(), spawned->GetParentCell() ? spawned->GetParentCell()->GetFormID() : 0,
                cell->GetFormID());
        }

        // EditorID of the Spawn= (or the form's name, for a specific quest monster) + the ref's real name: for a
        // LeveledActor it's the NPC the list resolved to, not the list.
        const char* baseName = base->GetName();
        const char* refName = spawned->GetName();

        logger::info(
            "Ecosystem '{}': spawned {} [{:08X}] (\"{}\") ref {:08X} in cell {:08X} at ({:.0f}, {:.0f}, {:.0f}), "
            "{:.0f} units from the player",
            ecosystem, !member.editorID.empty() ? member.editorID : ((baseName && *baseName) ? baseName : "<unnamed>"),
            base->GetFormID(), (refName && *refName) ? refName : "-", spawned->GetFormID(), cell->GetFormID(), pos.x,
            pos.y, pos.z, player->GetPosition().GetDistance(pos));

        return spawned;
    }

    // SpawnNearWater=: among several candidates on the SAME ring (the min/max distance from the player is already
    // respected by PickCandidate), keeps the one closest to water that also matches the ecosystem and has valid
    // ground/navmesh. If no candidate has water nearby, keeps the original point.
    void RefineTowardWater(RE::PlayerCharacter* player, RE::TESWorldSpace* ws, float minDist, float maxDist,
                           const std::string& ecosystem, RE::NiPoint3& pos, RE::TESObjectCELL*& cell) {
        Perf::Scope scope(Perf::NearWater);
        constexpr int kCandidates = 16;  // PickCandidate attempts (some land in front of the player)
        constexpr float kMaxWaterSearch = 2048.0f;

        struct Candidate {
            RE::NiPoint3 pos;
            RE::TESObjectCELL* cell = nullptr;
            float waterDistance = 0.0f;
        };

        std::vector<Candidate> candidates;

        candidates.push_back({pos, cell, Engine::DistanceToWater(pos, kMaxWaterSearch)});

        for (int i = 0; i < kCandidates; ++i) {
            RE::NiPoint3 candidatePos;
            RE::TESObjectCELL* candidateCell = nullptr;

            if (!PickCandidate(player, minDist, maxDist, candidatePos, candidateCell)) {
                continue;
            }

            if (!EcosystemMatchesAt(ecosystem, candidateCell, ws, candidatePos)) {
                continue;
            }

            candidates.push_back({candidatePos, candidateCell, Engine::DistanceToWater(candidatePos, kMaxWaterSearch)});
        }

        std::stable_sort(candidates.begin(), candidates.end(),
                         [](const Candidate& a, const Candidate& b) { return a.waterDistance < b.waterDistance; });

        for (const auto& candidate : candidates) {
            if (!std::isfinite(candidate.waterDistance)) {
                break;  // no water nearby in any of the rest
            }

            RE::NiPoint3 probe = candidate.pos;

            if (!TimedFindGroundPoint(candidate.cell, probe)) {
                continue;
            }

            logger::debug("Ecosystem '{}': SpawnNearWater picked a point {:.0f} units from water ({} candidates)",
                          ecosystem, candidate.waterDistance, candidates.size());

            pos = candidate.pos;
            cell = candidate.cell;

            return;
        }
    }

    // Tries to spawn ONE GROUP (Spawn=...(Min-Max)): the first monster goes at the drawn point; the others land near it
    // (150-500 units), each at a point passing the same ground/navmesh/water validation. An extra that finds no valid
    // point in kExtraPlacementTries attempts is simply dropped (the group comes out smaller). maxGroup caps the group
    // size (ambient uses it to not exceed MaxActive); an empty result = couldn't spawn anything.
    std::vector<RE::TESObjectREFR*> AttemptSpawn(RE::PlayerCharacter* player, RE::TESWorldSpace* ws, float minDist,
                                                 float maxDist, int attempts, int maxGroup, const std::string* onlyName,
                                                 RE::TESBoundObject* forcedBase, int forcedCount,
                                                 bool interiorEntry = false) {
        Perf::Scope whole(Perf::WholeAttempt);
        constexpr int kExtraPlacementTries = 6;
        constexpr float kGroupMinRadius = 150.0f;
        constexpr float kGroupMaxRadius = 500.0f;

        std::vector<RE::TESObjectREFR*> group;

        auto* playerCell = player->GetParentCell();
        const bool interior = playerCell && playerCell->IsInteriorCell();

        float maxVertical = kInteriorMaxVerticalDelta;

        if (interior) {
            // Interiors have their own distances. At entry the cell is still loading: anywhere on the navmesh works.
            const auto& settings = SettingsManager::GetEcosystemSettings();

            minDist = S(settings.interiorMinDistance);
            maxDist = interiorEntry ? (std::numeric_limits<float>::max)() : S(settings.interiorMaxDistance);

            if (interiorEntry) {
                maxVertical = (std::numeric_limits<float>::max)();
            }
        }

        for (int i = 0; i < attempts; ++i) {
            RE::NiPoint3 pos;
            RE::TESObjectCELL* cell = nullptr;

            if (interior) {
                cell = playerCell;

                if (!PickInteriorCandidate(player, cell, minDist, maxDist, maxVertical, pos)) {
                    continue;
                }

                // At entry nothing is on screen yet. Later (a quest request made inside) it must be out of sight.
                if (!interiorEntry && Engine::PointVisibleFromPlayer(player, cell, pos)) {
                    continue;
                }
            } else if (!PickCandidate(player, minDist, maxDist, pos, cell)) {
                continue;
            }

            const auto choice = ChooseSpawn(cell, ws, pos, onlyName, forcedBase, forcedCount);

            if (choice.members.empty()) {
                continue;
            }

            // Chance= of the drawn ecosystem: only for ambient (onlyName == nullptr); a quest request doesn't roll. If it
            // fails, the whole attempt ends (no other point is tried): otherwise the tick's several attempts would add up and
            // the real chance would be much higher.
            if (!onlyName && choice.chance < 100.0f && RandomRange(0.0f, 100.0f) >= choice.chance) {
                logger::debug("Ecosystem '{}': Chance of {:.0f}% failed, ambient attempt cancelled",
                              choice.ecosystem, choice.chance);

                return group;
            }

            // The list of who spawns: each member enters as many times as its rolled quantity. maxGroup trims the excess
            // (the last members drop first).
            std::vector<const ResolvedMember*> roster;

            for (const auto& member : choice.members) {
                const int amount = RandomInt(member.minCount, member.maxCount);

                for (int k = 0; k < amount; ++k) {
                    roster.push_back(&member);
                }
            }

            const auto limit = static_cast<std::size_t>((std::max)(maxGroup, 1));

            if (roster.size() > limit) {
                roster.resize(limit);
            }

            if (roster.empty()) {
                continue;
            }

            if (!interior) {
                // SpawnNearWater=: swaps the point for the candidate closest to water (same ring)
                if (choice.nearWater) {
                    RefineTowardWater(player, ws, minDist, maxDist, choice.ecosystem, pos, cell);
                }

                // Only pay the navmesh cost after the ecosystem matched
                if (!TimedFindGroundPoint(cell, pos)) {
                    continue;
                }
            }

            auto* first = SpawnOne(player, *roster.front(), choice.ecosystem, pos, cell);

            if (!first) {
                continue;
            }

            group.push_back(first);

            Perf::Scope extras(Perf::GroupExtras);

            for (std::size_t index = 1; index < roster.size(); ++index) {
                for (int tryIndex = 0; tryIndex < kExtraPlacementTries; ++tryIndex) {
                    const float angle = RandomRange(0.0f, 6.2831853f);
                    const float radius = RandomRange(kGroupMinRadius, kGroupMaxRadius);

                    RE::NiPoint3 extraPos = pos;
                    extraPos.x += std::cos(angle) * radius;
                    extraPos.y += std::sin(angle) * radius;

                    RE::TESObjectCELL* extraCell = cell;

                    if (interior) {
                        if (!Engine::FindNavmeshPointNearZ(cell, extraPos, pos.z, 200.0f) ||
                            !PointFarFromRules(choice.ecosystem, extraPos, cell) ||
                            (!interiorEntry && Engine::PointVisibleFromPlayer(player, cell, extraPos))) {
                            continue;
                        }
                    }

                    if (auto* spawned = SpawnOne(player, *roster[index], choice.ecosystem, extraPos, extraCell)) {
                        group.push_back(spawned);
                        break;
                    }
                }
            }

            return group;
        }

        return group;
    }

    // =================================================================
    //  TICK
    // =================================================================

    // Phase 1: only Disable(): the engine takes the actor out of processing and unloads the 3D by itself. NEVER
    // SetDelete here.
    void QueueRemoval(RE::TESObjectREFR* ref, const char* why) {
        if (!ref) {
            return;
        }

        logger::info("Ecosystem: disabling {:08X} ({}), delete deferred", ref->GetFormID(), why);

        Engine::Disable(ref);

        g_pendingRemovals.push_back({ref->GetFormID(), std::chrono::steady_clock::now()});
    }

    void RemoveInteriorRecordActors(const InteriorRecord& record, const char* why) {
        for (const auto id : record.actors) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);

            // Dead ones too: after InteriorPersistHours the corpse leaves with its batch
            if (actor) {
                QueueRemoval(actor, why);
            }
        }
    }

    // Removes the batches that outlived InteriorPersistHours, except the one in the player's own cell (it's renewed on
    // the next entry). Call with g_runMutex held.
    void ExpireInteriorRecords(RE::TESObjectCELL* playerCell) {
        if (g_interiorRecords.empty()) {
            return;
        }

        const auto& settings = SettingsManager::GetEcosystemSettings();
        const double persistDays = static_cast<double>((std::max)(S(settings.interiorPersistHours), 0.0f)) / 24.0;
        const double now = CurrentGameDays();

        for (auto it = g_interiorRecords.begin(); it != g_interiorRecords.end();) {
            const bool expired = now - it->second.spawnDay >= persistDays;
            const bool underPlayer = playerCell && playerCell->GetFormID() == it->first;

            if (expired && !underPlayer) {
                RemoveInteriorRecordActors(it->second, "interior batch expired");
                it = g_interiorRecords.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Phase 2: SetDelete(true) only when the actor has been disabled for kRemovalMinDelay AND its 3D is no longer
    // loaded. If the 3D never unloads within kRemovalGiveUp, give up deleting (the actor stays merely disabled:
    // harmless) instead of risking the crash.
    void ProcessPendingRemovals() {
        if (g_pendingRemovals.empty()) {
            return;
        }

        const auto now = std::chrono::steady_clock::now();

        std::erase_if(g_pendingRemovals, [&](const PendingRemoval& pending) {
            auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(pending.id);

            if (!ref) {
                return true;  // already gone by itself
            }

            const auto elapsed = now - pending.since;

            if (elapsed < kRemovalMinDelay) {
                return false;
            }

            if (ref->Is3DLoaded()) {
                if (elapsed > kRemovalGiveUp) {
                    logger::warn("Ecosystem: {:08X} still has 3D loaded after {}s, leaving it disabled (not deleting)",
                                 pending.id, std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());

                    return true;
                }

                return false;
            }

            logger::info("Ecosystem: deleting {:08X} (3D unloaded)", pending.id);

            Engine::MarkDeleted(ref);

            return true;
        });
    }

    // [EcosystemSettings] ShowNotification=: ONE notification per spawn (a group of several monsters counts as one
    // spawn). Text in MonstersNearby= under [Notifications] in AWitchersAdventure.ini.
    void NotifyMonstersNearby() {
        if (S(SettingsManager::GetEcosystemSettings().showNotification) >= 0.5f) {
            AWANotification::NotificationManager::Show(AWANotification::Type::MonstersNearby);
        }
    }

    void TickRequests(RE::PlayerCharacter* player, RE::TESWorldSpace* ws, bool interiorEntry = false) {
        const auto& settings = SettingsManager::GetEcosystemSettings();

        // ---- expire ----

        std::vector<SpawnRequest> expired;
        const double now = CurrentGameDays();

        {
            std::scoped_lock lock(g_mutex);

            auto split = std::stable_partition(g_requests.begin(), g_requests.end(), [&](const SpawnRequest& r) {
                return r.expiryGameDays <= 0.0 || now < r.expiryGameDays;
            });

            expired.assign(split, g_requests.end());

            g_requests.erase(split, g_requests.end());
        }

        for (const auto& request : expired) {
            logger::info("Ecosystem request {} expired", request.id);

            SendFailed(request.owner, request.id, "timeout");
        }

        // ---- try to spawn ----

        std::vector<SpawnRequest> snapshot;

        {
            std::scoped_lock lock(g_mutex);

            snapshot = g_requests;
        }

        int processed = 0;

        for (const auto& request : snapshot) {
            if (processed++ >= kMaxRequestsPerTick) {
                break;
            }

            RE::TESBoundObject* forced = nullptr;

            if (request.spawnBase) {
                forced = RE::TESForm::LookupByID<RE::TESBoundObject>(request.spawnBase);

                if (!forced) {
                    {
                        std::scoped_lock lock(g_mutex);

                        std::erase_if(g_requests, [&](const SpawnRequest& r) { return r.id == request.id; });
                    }

                    SendFailed(request.owner, request.id, "spawn base invalido");

                    continue;
                }
            }

            auto group = AttemptSpawn(player, ws, S(settings.minDistance), S(settings.maxDistance),
                                      kRequestAttemptsPerTick, (std::numeric_limits<int>::max)(), &request.ecosystem,
                                      forced, request.count, interiorEntry);

            if (group.empty()) {
                continue;
            }

            bool stillOpen = false;

            {
                std::scoped_lock lock(g_mutex);

                stillOpen = std::erase_if(g_requests, [&](const SpawnRequest& r) { return r.id == request.id; }) > 0;
            }

            if (!stillOpen) {
                // Cancelled by Papyrus between the copy and the spawn: don't leave the monsters orphaned
                for (auto* spawned : group) {
                    QueueRemoval(spawned, "request cancelled");
                }

                continue;
            }

            logger::info("Ecosystem request {} fulfilled by ecosystem '{}' ({} monster(s), first ref {:X})",
                         request.id, request.ecosystem, group.size(), group.front()->GetFormID());

            // One OnEcosystemSpawn PER monster in the group, all with the same requestID (a group of 1 = exactly the previous
            // behavior).
            for (auto* spawned : group) {
                SendSpawned(request.owner, request.id, spawned);
            }

            NotifyMonstersNearby();
        }
    }

    void CleanupAmbient(RE::PlayerCharacter* player, float cleanupDistance) {
        const auto playerPos = player->GetPosition();
        auto* playerCell = player->GetParentCell();

        std::erase_if(g_ambient, [&](RE::FormID id) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);

            if (!actor || actor->IsDead()) {
                return true;  // died/vanished: stops counting (the body stays, it's loot)
            }

            // Positions of different spaces (exterior <-> interior, or two interiors) can't be compared: the monster
            // belongs to a place the player left.
            auto* actorCell = actor->GetParentCell();

            const bool sameSpace =
                actorCell && playerCell &&
                (actorCell == playerCell || (actorCell->IsExteriorCell() && playerCell->IsExteriorCell()));

            if (!sameSpace) {
                if (!actor->IsInCombat()) {
                    QueueRemoval(actor, "ambient left behind");
                }

                return true;
            }

            if (cleanupDistance > 0.0f && !actor->IsInCombat() &&
                actor->GetPosition().GetDistance(playerPos) > cleanupDistance) {
                QueueRemoval(actor, "ambient cleanup");

                return true;
            }

            return false;
        });
    }

    void TickAmbient(RE::PlayerCharacter* player, RE::TESWorldSpace* ws) {
        const auto& settings = SettingsManager::GetEcosystemSettings();

        if (S(settings.enabled) < 0.5f) {
            return;
        }

        CleanupAmbient(player, S(settings.cleanupDistance));

        if (player->IsInCombat()) {
            return;
        }

        const auto now = std::chrono::steady_clock::now();

        if (now - g_lastAmbientAttempt < std::chrono::duration<float>(S(settings.interval))) {
            return;
        }

        g_lastAmbientAttempt = now;

        const auto maxActive = static_cast<std::size_t>((std::max)(S(settings.maxActive), 0.0f));

        if (g_ambient.size() >= maxActive) {
            return;
        }

        if (RandomRange(0.0f, 100.0f) >= S(settings.chance)) {
            return;
        }

        // The group never exceeds MaxActive: the remaining free slots cap its size.
        const int freeSlots = static_cast<int>(maxActive - g_ambient.size());

        auto group = AttemptSpawn(player, ws, S(settings.minDistance), S(settings.maxDistance), kAmbientAttemptsPerTick,
                                  freeSlots, nullptr, nullptr, 0);

        if (group.empty()) {
            return;
        }

        for (auto* spawned : group) {
            g_ambient.push_back(spawned->GetFormID());
        }

        logger::info("Ecosystem ambient spawn: {} monster(s) (first ref {:X}), {} active", group.size(),
                     group.front()->GetFormID(), g_ambient.size());

        NotifyMonstersNearby();
    }

    void Tick() {
        std::scoped_lock run(g_runMutex);
        Perf::Scope tickScope(Perf::TickTotal);
        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player || !player->Is3DLoaded()) {
            return;
        }

        auto* ui = RE::UI::GetSingleton();

        if (ui && ui->GameIsPaused()) {
            return;
        }

        ProcessPendingRemovals();

        auto* parentCell = player->GetParentCell();

        ExpireInteriorRecords(parentCell);

        if (!parentCell) {
            return;
        }

        if (parentCell->IsInteriorCell()) {
            // Interiors: the ambient spawn happens ONCE, on entering (CellLoadedSink below). Here only the cleanup and
            // the quest requests still waiting for a spot.
            const auto& settings = SettingsManager::GetEcosystemSettings();

            if (S(settings.enabled) >= 0.5f) {
                CleanupAmbient(player, S(settings.cleanupDistance));
            }

            TickRequests(player, nullptr);

            return;
        }

        auto* ws = player->GetWorldspace();

        if (!ws) {
            return;
        }

        TickRequests(player, ws);
        TickAmbient(player, ws);
    }


    // Spawns the ambient monsters of an interior when the player enters it, while the cell is still loading, so there
    // is no pop-in. The batch then stays in the cell for InteriorPersistHours of game time (see ExpireInteriorRecords).
    void SpawnOnInteriorEntry(RE::TESObjectCELL* cell) {
        std::scoped_lock run(g_runMutex);

        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player || !cell || !cell->IsInteriorCell()) {
            return;
        }

        if (player->GetParentCell() != cell) {
            logger::debug("Ecosystem interior entry: cell {:08X} loaded but it isn't the player's cell, skipped",
                          cell->GetFormID());
            return;
        }

        const auto& settings = SettingsManager::GetEcosystemSettings();

        if (S(settings.enabled) < 0.5f) {
            return;
        }

        // Quests waiting for a spot are served here too (same "anywhere" mode).
        TickRequests(player, nullptr, true);

        const RE::FormID cellID = cell->GetFormID();
        const double now = CurrentGameDays();
        const double persistDays = static_cast<double>((std::max)(S(settings.interiorPersistHours), 0.0f)) / 24.0;

        if (auto it = g_interiorRecords.find(cellID); it != g_interiorRecords.end()) {
            const double ageDays = now - it->second.spawnDay;

            if (ageDays < persistDays) {
                logger::info("Ecosystem interior entry: cell {:08X} already populated ({:.1f}h ago, persists {:.0f}h)",
                             cellID, ageDays * 24.0, persistDays * 24.0);
                return;
            }

            // Expired: the survivors go, a new batch comes
            RemoveInteriorRecordActors(it->second, "interior batch renewed");
            g_interiorRecords.erase(it);
        }

        // Does any ecosystem apply to this interior at all? Saves the navmesh scans below when none does.
        if (ChooseSpawn(cell, nullptr, player->GetPosition(), nullptr, nullptr, 0).members.empty()) {
            logger::debug("Ecosystem interior entry: no ecosystem matches cell {:08X}", cellID);
            return;
        }

        constexpr int kMaxGroupsPerEntry = 8;
        constexpr int kAttemptsPerGroup = 6;

        const float chance = S(settings.interiorChance);
        int freeSlots = static_cast<int>((std::max)(S(settings.interiorMaxActive), 0.0f));
        int groups = 0;

        InteriorRecord record;
        record.spawnDay = now;

        for (int i = 0; i < kMaxGroupsPerEntry && freeSlots > 0; ++i) {
            if (RandomRange(0.0f, 100.0f) >= chance) {
                continue;
            }

            auto group =
                AttemptSpawn(player, nullptr, 0.0f, 0.0f, kAttemptsPerGroup, freeSlots, nullptr, nullptr, 0, true);

            if (group.empty()) {
                continue;
            }

            for (auto* spawned : group) {
                record.actors.push_back(spawned->GetFormID());
            }

            freeSlots -= static_cast<int>(group.size());
            ++groups;
        }

        if (record.actors.empty()) {
            logger::info("Ecosystem interior entry: nothing spawned in cell {:08X}", cellID);
            return;
        }

        logger::info("Ecosystem interior entry: {} group(s), {} monster(s) spawned in cell {:08X}", groups,
                     record.actors.size(), cellID);

        g_interiorRecords[cellID] = std::move(record);

        NotifyMonstersNearby();
    }

    class CellLoadedSink : public RE::BSTEventSink<RE::TESCellFullyLoadedEvent> {
    public:
        static CellLoadedSink* GetSingleton() {
            static CellLoadedSink singleton;
            return &singleton;
        }

        RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent* event,
                                              RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override {
            if (event && event->cell && event->cell->IsInteriorCell()) {
                SpawnOnInteriorEntry(event->cell);
            }

            return RE::BSEventNotifyControl::kContinue;
        }

    private:
        CellLoadedSink() = default;
    };

    // =================================================================
    //  SERIALIZATION (local helpers: only WriteRecordData/ReadRecordData)
    // =================================================================

    template <class T>
    void W(SKSE::SerializationInterface* s, const T& value) {
        s->WriteRecordData(&value, static_cast<std::uint32_t>(sizeof(T)));
    }

    template <class T>
    bool R(SKSE::SerializationInterface* s, T& value) {
        return s->ReadRecordData(&value, static_cast<std::uint32_t>(sizeof(T))) == sizeof(T);
    }

    void WStr(SKSE::SerializationInterface* s, const std::string& value) {
        W(s, static_cast<std::uint32_t>(value.size()));

        if (!value.empty()) {
            s->WriteRecordData(value.data(), static_cast<std::uint32_t>(value.size()));
        }
    }

    bool RStr(SKSE::SerializationInterface* s, std::string& out) {
        std::uint32_t size = 0;

        if (!R(s, size) || size > 4096) {
            return false;
        }

        out.resize(size);

        return size == 0 || s->ReadRecordData(out.data(), size) == size;
    }
}

// =====================================================================
//  PUBLIC API
// =====================================================================

void EcosystemManager::ResolveConfig() {
    std::vector<ResolvedEcosystem> resolved;

    // Precompiles the [Hold:] sections into a (worldspace, cell) -> id table. File order: the first declaration of a
    // cell keeps it.
    std::unordered_map<std::uint64_t, std::uint16_t> holdGrid;
    std::vector<std::pair<std::string, std::uint16_t>> holdIds;

    {
        constexpr long long kMaxRectCells = 250000;
        std::uint16_t nextHoldId = 1;

        for (const auto& hold : ConfigManager::GetHolds()) {
            RE::FormID wsID = 0;

            if (!hold.worldspace.empty()) {
                auto* holdWorldspace = ResolveForm<RE::TESWorldSpace>(hold.worldspace);

                if (!holdWorldspace) {
                    ConfigLog::Get()->error("Hold '{}': Worldspace='{}' did not resolve -- hold ignored", hold.name,
                                  hold.worldspace);
                    continue;
                }

                wsID = holdWorldspace->GetFormID();
            }

            const std::uint16_t id = nextHoldId++;
            std::size_t painted = 0;

            holdIds.emplace_back(hold.name, id);

            for (const auto& rect : hold.rects) {
                const long long area = static_cast<long long>(rect.xMax - rect.xMin + 1) *
                                       static_cast<long long>(rect.yMax - rect.yMin + 1);

                if (area > kMaxRectCells || rect.xMin < -32768 || rect.xMax > 32767 || rect.yMin < -32768 ||
                    rect.yMax > 32767) {
                    ConfigLog::Get()->warn("Hold '{}': rectangle ({}..{}, {}..{}) out of bounds, ignored", hold.name, rect.xMin,
                                 rect.xMax, rect.yMin, rect.yMax);
                    continue;
                }

                for (int y = rect.yMin; y <= rect.yMax; ++y) {
                    for (int x = rect.xMin; x <= rect.xMax; ++x) {
                        if (holdGrid.emplace(HoldKey(wsID, x, y), id).second) {
                            ++painted;
                        }
                    }
                }
            }

            ConfigLog::Get()->info("Hold '{}': {} cell(s) precompiled", hold.name, painted);
        }
    }

    {
        auto table = std::make_shared<HoldTable>();
        table->grid = holdGrid;
        table->ids = holdIds;

        std::unique_lock lock(g_holdTableMutex);
        g_holdTable = std::move(table);
    }

    for (const auto& cfg : ConfigManager::GetEcosystems()) {
        ResolvedEcosystem eco;

        eco.config = cfg;

        ConfigUtils::ResolveNumericValue(eco.config.weight);
        ConfigUtils::ResolveNumericValue(eco.config.chance);

        std::size_t unresolved = 0;

        if (!cfg.worldspace.empty()) {
            eco.worldspace = ResolveForm<RE::TESWorldSpace>(cfg.worldspace);

            if (!eco.worldspace) {
                ConfigLog::Get()->error("Ecosystem '{}': Worldspace='{}' did not resolve -- ecosystem disabled", cfg.name,
                              cfg.worldspace);
                continue;
            }
        }

        ResolveList<RE::TESRegion>(cfg.regions, eco.regions, cfg.name, "Region", unresolved);
        ResolveList<RE::BGSKeyword>(cfg.locationKeywords, eco.locationKeywords, cfg.name, "LocationKeyword",
                                    unresolved);
        ResolveList<RE::BGSKeyword>(cfg.excludeLocationKeywords, eco.excludeKeywords, cfg.name,
                                    "ExcludeLocationKeyword", unresolved);
        ResolveList<RE::BGSLocation>(cfg.locations, eco.locations, cfg.name, "Location", unresolved);
        ResolveList<RE::BGSLocation>(cfg.excludeLocations, eco.excludeLocations, cfg.name, "ExcludeLocation",
                                     unresolved);
        ResolveList<RE::BGSEncounterZone>(cfg.encounterZones, eco.encounterZones, cfg.name, "EncounterZone",
                                          unresolved);
        ResolveList<RE::BGSEncounterZone>(cfg.excludeEncounterZones, eco.excludeEncounterZones, cfg.name,
                                          "ExcludeEncounterZone", unresolved);

        for (const auto& holdName : cfg.holds) {
            auto it = std::find_if(holdIds.begin(), holdIds.end(),
                                   [&](const auto& entry) { return ConfigUtils::KeyEquals(entry.first, holdName); });

            if (it != holdIds.end()) {
                eco.holdIds.push_back(it->second);
            } else {
                ++unresolved;
                ConfigLog::Get()->warn("Ecosystem '{}': Hold='{}' does not exist (no valid [Hold:{}])", cfg.name, holdName,
                             holdName);
            }
        }

        for (const auto& name : cfg.hasObjects) {
            if (auto* form = ResolveForm<RE::TESForm>(name)) {
                Engine::CollectBaseIDs(form, eco.hasObjects);
            } else {
                ++unresolved;
                ConfigLog::Get()->warn("Ecosystem '{}': HasObject='{}' did not resolve to any form", cfg.name, name);
            }
        }

        for (const auto& awayRule : cfg.awayFrom) {
            auto* form = ResolveForm<RE::TESForm>(awayRule.editorID);

            if (!form) {
                ++unresolved;
                ConfigLog::Get()->warn("Ecosystem '{}': HasNotObject/SpawnAwayFrom='{}' did not resolve to any form", cfg.name,
                             awayRule.editorID);
                continue;
            }

            ResolvedAwayRule resolvedRule;

            if (awayRule.distance > 0.0f) {
                resolvedRule.distance = awayRule.distance;
            } else {
                ConfigLog::Get()->info("Ecosystem '{}': '{}' has no distance -- using the default of {:.0f} units", cfg.name,
                             awayRule.editorID, kDefaultAwayDistance);
            }

            Engine::CollectBaseIDs(form, resolvedRule.bases);

            if (!resolvedRule.bases.empty()) {
                eco.awayRules.push_back(std::move(resolvedRule));
            }
        }

        // Region=/LocationKeyword= that didn't resolve must NEVER become "no filter" (the ecosystem would match
        // everywhere). If the list was declared and no item resolved, it gets disabled.
        if ((!cfg.regions.empty() && eco.regions.empty()) ||
            (!cfg.locationKeywords.empty() && eco.locationKeywords.empty()) ||
            (!cfg.encounterZones.empty() && eco.encounterZones.empty()) ||
            (!cfg.locations.empty() && eco.locations.empty()) || (!cfg.holds.empty() && eco.holdIds.empty()) ||
            (!cfg.hasObjects.empty() && eco.hasObjects.empty())) {
            ConfigLog::Get()->error(
                "Ecosystem '{}': none of Region=/LocationKeyword=/Location=/Hold=/HasObject= resolved -- ecosystem "
                "disabled",
                cfg.name);
            continue;
        }

        if (cfg.place != EcosystemPlace::Exterior) {
            if (cfg.locations.empty() && cfg.locationKeywords.empty() && cfg.encounterZones.empty() &&
                cfg.hasObjects.empty()) {
                ConfigLog::Get()->error(
                    "Ecosystem '{}': Place=Interior/Both needs Location=, LocationKeyword=, EncounterZone= or "
                    "HasObject=, otherwise it would match EVERY interior -- ecosystem disabled",
                    cfg.name);
                continue;
            }

            if (UsesExteriorOnlyFilters(cfg)) {
                ConfigLog::Get()->warn(
                    "Ecosystem '{}': Worldspace/XtoX/YtoY/Region/Hold/HasHeight/ExcludeCoordinates/HasWater/"
                    "SpawnNearWater only exist in the exterior: this ecosystem will never match in an interior",
                    cfg.name);
            }
        }

        for (const auto& entry : eco.config.spawns) {
            ResolvedSpawn resolvedSpawn;
            bool allResolved = true;

            for (const auto& member : entry.members) {
                auto* base = ResolveForm<RE::TESBoundObject>(member.editorID);

                const bool isActor = base && (base->As<RE::TESNPC>() || base->As<RE::TESLevCharacter>());

                if (!isActor) {
                    ConfigLog::Get()->warn(
                        "Ecosystem '{}': Spawn='{}:{}' is not a valid Actor/LeveledActor, ignoring the whole "
                        "entry",
                        cfg.name, member.type, member.editorID);
                    allResolved = false;
                    break;
                }

                resolvedSpawn.members.push_back({base, member.minCount, member.maxCount, member.editorID});
            }

            if (!allResolved || resolvedSpawn.members.empty()) {
                continue;
            }

            NumericValue weight = entry.weight;

            ConfigUtils::ResolveNumericValue(weight);

            resolvedSpawn.weight = S(weight);

            eco.spawns.push_back(std::move(resolvedSpawn));
        }

        if (eco.config.mode != EcosystemMode::OnDemand && eco.spawns.empty()) {
            ConfigLog::Get()->warn("Ecosystem '{}': Mode allows Ambient but it has no valid Spawn=", cfg.name);
        }

        resolved.push_back(std::move(eco));
    }

    auto& settings = SettingsManager::GetMutableEcosystemSettings();

    ConfigUtils::ResolveNumericValue(settings.enabled);
    ConfigUtils::ResolveNumericValue(settings.maxActive);
    ConfigUtils::ResolveNumericValue(settings.interval);
    ConfigUtils::ResolveNumericValue(settings.chance);
    ConfigUtils::ResolveNumericValue(settings.minDistance);
    ConfigUtils::ResolveNumericValue(settings.maxDistance);
    ConfigUtils::ResolveNumericValue(settings.cleanupDistance);
    ConfigUtils::ResolveNumericValue(settings.showNotification);
    ConfigUtils::ResolveNumericValue(settings.actorThreshold);
    ConfigUtils::ResolveNumericValue(settings.doorThreshold);
    ConfigUtils::ResolveNumericValue(settings.interiorMaxActive);
    ConfigUtils::ResolveNumericValue(settings.interiorChance);
    ConfigUtils::ResolveNumericValue(settings.interiorMinDistance);
    ConfigUtils::ResolveNumericValue(settings.interiorMaxDistance);
    ConfigUtils::ResolveNumericValue(settings.interiorPersistHours);

    // ActorKeyword=: if the list was written but no keyword resolved, fall back to the default (every living actor
    // counts) instead of counting nobody, with an error in the log.
    std::vector<RE::BGSKeyword*> actorKeywords;

    for (const auto& name : settings.actorKeywords) {
        if (auto* keyword = ResolveForm<RE::BGSKeyword>(name)) {
            actorKeywords.push_back(keyword);
        } else {
            ConfigLog::Get()->warn("[EcosystemSettings] ActorKeyword='{}' did not resolve to any Keyword", name);
        }
    }

    if (!settings.actorKeywords.empty() && actorKeywords.empty()) {
        ConfigLog::Get()->error(
            "[EcosystemSettings] no ActorKeyword= resolved -- every living actor will count toward ActorThreshold");
    }

    {
        std::scoped_lock lock(g_mutex);

        g_holdGrid = std::move(holdGrid);

        g_watchedBases.clear();

        g_awayBases.clear();

        for (const auto& eco : resolved) {
            g_watchedBases.insert(eco.hasObjects.begin(), eco.hasObjects.end());

            for (const auto& rule : eco.awayRules) {
                g_awayBases.insert(rule.bases.begin(), rule.bases.end());
            }
        }

        g_ecosystems = std::move(resolved);
        g_actorKeywords = std::move(actorKeywords);

        g_settledCache.clear();
        g_waterCache.clear();
        g_cellBasesCache.clear();
        g_cellPositionsCache.clear();
    }

    ConfigLog::Get()->info("EcosystemManager: ecosystems resolved");
}

bool EcosystemManager::IsInAnyHold(RE::TESObjectREFR* ref, const std::vector<std::string>& holdNames) {
    if (!ref || holdNames.empty()) {
        return false;
    }

    std::shared_ptr<const HoldTable> table;

    {
        std::shared_lock lock(g_holdTableMutex);
        table = g_holdTable;
    }

    if (!table || table->ids.empty()) {
        return false;
    }

    auto* cell = ref->GetParentCell();

    if (cell && !cell->IsExteriorCell()) {
        return false;
    }

    int cx = 0;
    int cy = 0;

    if (!cell || !Engine::GetCellCoords(cell, cx, cy)) {
        const auto pos = ref->GetPosition();

        cx = static_cast<int>(std::floor(pos.x / 4096.0f));
        cy = static_cast<int>(std::floor(pos.y / 4096.0f));
    }

    auto* ws = ref->GetWorldspace();

    const auto holdId = HoldIdIn(*table, ws ? ws->GetFormID() : 0, cx, cy);

    if (holdId == 0) {
        return false;
    }

    for (const auto& name : holdNames) {
        for (const auto& [holdName, id] : table->ids) {
            if (id == holdId && ConfigUtils::KeyEquals(holdName, name)) {
                return true;
            }
        }
    }

    return false;
}

void EcosystemManager::Install() {
    if (g_installed) {
        logger::warn("EcosystemManager already installed!");
        return;
    }

    g_installed = true;

    SchedulerManager::RegisterTask("EcosystemManagerTick", Tick, kTickInterval, false);

    if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
        holder->AddEventSink(CellLoadedSink::GetSingleton());
    }

    logger::info("EcosystemManager installed");
}

std::int32_t EcosystemManager::Request(RE::TESForm* owner, const std::string& ecosystem, RE::TESForm* spawnBase,
                                       float timeoutGameHours, int count) {
    constexpr int kMaxRequestCount = 20;

    if (!owner) {
        logger::warn("RequestEcosystemSpawn: owner is null");
        return 0;
    }

    if (spawnBase && !spawnBase->As<RE::TESBoundObject>()) {
        logger::warn("RequestEcosystemSpawn: spawn base '{:X}' is not a spawnable form", spawnBase->GetFormID());
        return 0;
    }

    std::scoped_lock lock(g_mutex);

    const bool exists = std::any_of(g_ecosystems.begin(), g_ecosystems.end(), [&](const ResolvedEcosystem& eco) {
        return eco.config.name == ecosystem && eco.config.mode != EcosystemMode::Ambient;
    });

    if (!exists) {
        logger::warn("RequestEcosystemSpawn: ecosystem '{}' does not exist (or is Mode=Ambient)", ecosystem);
        return 0;
    }

    SpawnRequest request;

    request.id = g_nextRequestID++;
    request.owner = owner->GetFormID();
    request.spawnBase = spawnBase ? spawnBase->GetFormID() : 0;
    request.ecosystem = ecosystem;
    request.expiryGameDays = timeoutGameHours > 0.0f ? CurrentGameDays() + (timeoutGameHours / 24.0) : 0.0;

    if (spawnBase) {
        request.count = std::clamp(count, 1, kMaxRequestCount);
    } else if (count > 1) {
        logger::warn(
            "RequestEcosystemSpawn: aiCount {} only applies when a specific monster (akSpawnBase) is given -- "
            "ignoring it (the group size comes from the ecosystem's Spawn=)",
            count);
    }

    g_requests.push_back(request);

    logger::info("Ecosystem request {} aberto: owner={:X} ecosystem='{}' count={}", request.id, request.owner,
                 ecosystem, request.count);

    return request.id;
}

void EcosystemManager::Cancel(std::int32_t requestID) {
    std::scoped_lock lock(g_mutex);

    std::erase_if(g_requests, [&](const SpawnRequest& r) { return r.id == requestID; });
}

void EcosystemManager::ClearRuntimeState() {
    std::scoped_lock lock(g_runMutex, g_mutex);

    g_requests.clear();
    g_settledCache.clear();
    g_waterCache.clear();
    g_cellBasesCache.clear();
    g_cellPositionsCache.clear();
    g_interiorRecords.clear();
    g_nextRequestID = 1;


    g_ambient.clear();
    g_pendingRemovals.clear();
    g_lastAmbientAttempt = {};

    logger::info("EcosystemManager runtime state cleared");
}

void EcosystemManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t) {
    // This manager's record is versioned here, inside (the 'version' AWASerialization passes is the plugin's generic
    // v2 added SpawnRequest::count after the ecosystem name; v3 added the interior batches.
    constexpr std::uint32_t kRecordVersion = 3;

    if (!serialization->OpenRecord(recordType, kRecordVersion)) {
        logger::error("Failed to open ecosystem record");
        return;
    }

    std::scoped_lock lock(g_runMutex, g_mutex);

    W(serialization, g_nextRequestID);

    W(serialization, static_cast<std::uint32_t>(g_requests.size()));

    for (const auto& request : g_requests) {
        W(serialization, request.id);
        W(serialization, request.owner);
        W(serialization, request.spawnBase);
        W(serialization, request.expiryGameDays);
        WStr(serialization, request.ecosystem);
        W(serialization, request.count);
    }

    W(serialization, static_cast<std::uint32_t>(g_ambient.size()));

    for (auto id : g_ambient) {
        W(serialization, id);
    }

    W(serialization, static_cast<std::uint32_t>(g_interiorRecords.size()));

    for (const auto& [cellID, record] : g_interiorRecords) {
        W(serialization, cellID);
        W(serialization, record.spawnDay);
        W(serialization, static_cast<std::uint32_t>(record.actors.size()));

        for (const auto id : record.actors) {
            W(serialization, id);
        }
    }
}

void EcosystemManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t version) {
    std::scoped_lock lock(g_runMutex, g_mutex);

    if (!R(serialization, g_nextRequestID)) {
        return;
    }

    std::uint32_t requestCount = 0;

    if (!R(serialization, requestCount)) {
        return;
    }

    for (std::uint32_t i = 0; i < requestCount; ++i) {
        SpawnRequest request;

        RE::FormID oldOwner = 0;
        RE::FormID oldBase = 0;

        if (!R(serialization, request.id) || !R(serialization, oldOwner) || !R(serialization, oldBase) ||
            !R(serialization, request.expiryGameDays) || !RStr(serialization, request.ecosystem) ||
            (version >= 2 && !R(serialization, request.count))) {
            logger::error("Ecosystem record corrupted, aborting read");
            return;
        }

        if (!serialization->ResolveFormID(oldOwner, request.owner)) {
            logger::warn("Ecosystem request {}: owner no longer resolves, dropped", request.id);
            continue;
        }

        if (oldBase != 0 && !serialization->ResolveFormID(oldBase, request.spawnBase)) {
            logger::warn("Ecosystem request {}: spawn base no longer resolves, dropped", request.id);
            continue;
        }

        g_requests.push_back(std::move(request));
    }

    std::uint32_t ambientCount = 0;

    if (!R(serialization, ambientCount)) {
        return;
    }

    for (std::uint32_t i = 0; i < ambientCount; ++i) {
        RE::FormID oldID = 0;
        RE::FormID newID = 0;

        if (!R(serialization, oldID)) {
            return;
        }

        if (serialization->ResolveFormID(oldID, newID)) {
            g_ambient.push_back(newID);
        }
    }

    if (version < 3) {
        return;
    }

    std::uint32_t recordCount = 0;

    if (!R(serialization, recordCount)) {
        return;
    }

    for (std::uint32_t i = 0; i < recordCount; ++i) {
        RE::FormID oldCell = 0;
        InteriorRecord record;
        std::uint32_t actorCount = 0;

        if (!R(serialization, oldCell) || !R(serialization, record.spawnDay) || !R(serialization, actorCount)) {
            return;
        }

        for (std::uint32_t k = 0; k < actorCount; ++k) {
            RE::FormID oldID = 0;
            RE::FormID newID = 0;

            if (!R(serialization, oldID)) {
                return;
            }

            if (serialization->ResolveFormID(oldID, newID)) {
                record.actors.push_back(newID);
            }
        }

        RE::FormID newCell = 0;

        if (serialization->ResolveFormID(oldCell, newCell)) {
            g_interiorRecords[newCell] = std::move(record);
        }
    }
}


RE::TESObjectREFR* EcosystemManager::PlaceAtNavmesh(RE::TESObjectREFR* origin, RE::TESBoundObject* base, float minDist,
                                                    float maxDist, float maxHeightDiff, int attempts) {
    if (!origin || !base) {
        return nullptr;
    }

    minDist = (std::max)(0.0f, minDist);
    maxDist = (std::max)(minDist, maxDist);
    maxHeightDiff = (std::max)(1.0f, maxHeightDiff);
    attempts = std::clamp(attempts, 1, 100);

    const RE::NiPoint3 center = origin->GetPosition();

    // Interior: the navmesh lives in the ref's own cell, there's no exterior grid
    auto* originCell = origin->GetParentCell();
    const bool interior = originCell && !originCell->IsExteriorCell();

    for (int i = 0; i < attempts; ++i) {
        const float angle = RandomRange(0.0f, 6.2831853f);
        const float dist = RandomRange(minDist, maxDist);

        RE::NiPoint3 pos = center;
        pos.x += std::cos(angle) * dist;
        pos.y += std::sin(angle) * dist;

        auto* cell = interior ? originCell : Engine::GetLoadedCellAt(pos);

        if (!cell || !Engine::FindNavmeshPointNearZ(cell, pos, center.z, maxHeightDiff)) {
            continue;
        }

        auto* placed = Engine::PlaceAt(origin, base, pos);

        if (!placed) {
            logger::warn("PlaceAtNavmesh: failed to place {:08X}", base->GetFormID());
            return nullptr;
        }

        if (placed->GetParentCell() != cell) {
            logger::warn("PlaceAtNavmesh: {:08X} ended in cell {:08X}, expected {:08X}", placed->GetFormID(),
                         placed->GetParentCell() ? placed->GetParentCell()->GetFormID() : 0, cell->GetFormID());
        }

        return placed;
    }

    logger::info("PlaceAtNavmesh: no valid navmesh point for {:08X} within {:.0f} units of Z {:.0f} after {} attempts",
                 base->GetFormID(), maxHeightDiff, center.z, attempts);

    return nullptr;
}

bool EcosystemManager::FindTeleportBehind(RE::TESObjectREFR* mover, RE::TESObjectREFR* target, float distance,
                                          float maxHeightDiff, RE::NiPoint3& outOffset, float& outYaw) {
    if (!mover || !target || mover == target) {
        return false;
    }

    auto* targetCell = target->GetParentCell();

    if (!targetCell) {
        return false;
    }

    distance = (std::max)(20.0f, distance);
    maxHeightDiff = (std::max)(1.0f, maxHeightDiff);

    const bool interior = !targetCell->IsExteriorCell();
    const RE::NiPoint3 center = target->GetPosition();
    const RE::NiPoint3 from = mover->GetPosition();

    constexpr float kPi = 3.14159265f;
    constexpr float kDeg = 0.0174532925f;

    // "behind" = continuing the mover -> target line, past the target (doesn't depend on where the target's
    // body/camera faces). Nearly the same point: the target's yaw.
    const float dx = center.x - from.x;
    const float dy = center.y - from.y;

    const float behind = (dx * dx + dy * dy > 1.0f) ? std::atan2(dx, dy) : target->GetAngleZ() + kPi;

    const float side = RandomRange(0.0f, 1.0f) < 0.5f ? 1.0f : -1.0f;  // which side to try first

    const float offsetsDeg[] = {0.0f, 40.0f, -40.0f, 80.0f, -80.0f, 120.0f, -120.0f};
    const float distances[] = {distance, distance * 0.6f};

    for (const float d : distances) {
        for (const float offset : offsetsDeg) {
            const float angle = behind + offset * side * kDeg;

            RE::NiPoint3 pos = center;
            pos.x += std::sin(angle) * d;
            pos.y += std::cos(angle) * d;

            auto* cell = interior ? targetCell : Engine::GetLoadedCellAt(pos);

            if (!cell || !Engine::FindNavmeshPointNearZ(cell, pos, center.z, maxHeightDiff)) {
                continue;
            }

            float yaw = std::atan2(center.x - pos.x, center.y - pos.y);  // face the target

            if (yaw < 0.0f) {
                yaw += 6.2831853f;
            }

            outOffset = RE::NiPoint3(pos.x - center.x, pos.y - center.y, pos.z - center.z);
            outYaw = yaw;

            logger::info(
                "FindTeleportBehind: mover {:08X} target {:08X} -> offset ({:.0f}, {:.0f}, {:.0f}), yaw {:.0f}",
                mover->GetFormID(), target->GetFormID(), outOffset.x, outOffset.y, outOffset.z, yaw / kDeg);

            return true;
        }
    }

    logger::info("FindTeleportBehind: no valid navmesh point around {:08X} for {:08X}", target->GetFormID(),
                 mover->GetFormID());

    return false;
}