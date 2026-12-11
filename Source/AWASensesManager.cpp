#include "AWASensesManager.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"  // FormUtils::LookupRef<T>(name) -- adjust to the header that declares it
#include "AWANotificationManager.h"
#include "AWASchedulerManager.h"
#include "AWASerializationUtils.h"
#include "AWATriggerManager.h"

#include "RE/Skyrim.h"

namespace logger = SKSE::log;

namespace {
    using Clock = std::chrono::steady_clock;

    constexpr float SHADER_DURATION = 4.0f;
    constexpr auto SHADER_REFRESH_INTERVAL = std::chrono::milliseconds(2000);
    constexpr auto TICK_INTERVAL = std::chrono::milliseconds(250);

    struct ResolvedFilter {
        struct Condition {
            RE::TESGlobal* global = nullptr;
            float value = 1.0f;
            bool notEqual = false;
        };

        std::vector<RE::BGSKeyword*> keywords;
        std::unordered_set<RE::FormID> forms;
        std::vector<Condition> conditions;  // all must hold (read live on every scan)
        RE::TESEffectShader* shader = nullptr;
        NumericValue radius;
    };

    // Resolved [Senses:] (immutable between Resolve() calls).
    struct Def {
        std::string name;
        std::vector<ResolvedFilter> filters;
        RE::TESImageSpaceModifier* introImod = nullptr;
        RE::TESImageSpaceModifier* mainImod = nullptr;
        RE::TESImageSpaceModifier* outroImod = nullptr;
        RE::BGSSoundDescriptorForm* introSound = nullptr;
        RE::BGSSoundDescriptorForm* outroSound = nullptr;
        NumericValue introDelay, imodStrength, scanInterval, outroDelay;
        TriggerManager::ActorFilter blockFilter;  // null = no Block=
        std::string failMessage;
    };

    struct SenseEntry {
        RE::ObjectRefHandle handle;
        std::int8_t filterIdx = 0;
        Clock::time_point lastRefresh{};
    };

    enum class State { Intro, On };

    struct Instance {
        std::shared_ptr<const Def> def;
        RE::ActorHandle center;
        State state = State::On;
        bool visuals = false;  // center is the player: imods/sounds apply

        Clock::time_point introEnd{};
        Clock::time_point lastScan{};

        std::vector<float> radii;                               // radius of each filter at the last scan
        std::unordered_map<RE::FormID, std::uint32_t> baseCache;  // base FormID -> bitmask of the filters it matches
        std::unordered_map<RE::FormID, SenseEntry> sensed;      // ref FormID -> entry
    };

    std::unordered_map<std::string, std::shared_ptr<const Def>> defs;
    std::unordered_map<std::string, Instance> running;
    std::vector<std::string> pendingRestore;
    SchedulerManager::TaskID tickTask = 0;

    struct PendingOutro {
        std::shared_ptr<const Def> def;
        RE::ActorHandle center;
        Clock::time_point end;
    };
    std::vector<PendingOutro> pendingOutros;

    void Tick();

    template <class T>
    T* Find(const std::string& name) {
        return name.empty() ? nullptr : FormUtils::LookupRef<T>(name);
    }

    // "Plugin.esp|0xFORMID" (what ParseTypedName leaves after "Sound:"). Sound Descriptors don't resolve by EditorID.
    RE::BGSSoundDescriptorForm* FindSound(const std::string& senses, const char* key, const std::string& value) {
        if (value.empty()) return nullptr;

        std::uint32_t formID = 0;
        std::string pluginName;

        RE::BGSSoundDescriptorForm* sound = nullptr;

        if (FormUtils::ParseFormIDField(value, formID, pluginName)) {
            if (auto* handler = RE::TESDataHandler::GetSingleton()) {
                sound = handler->LookupForm<RE::BGSSoundDescriptorForm>(formID, pluginName);
            }
        }

        if (!sound) {
            logger::warn("Senses '{}': {} '{}' not found (expected Sound:Plugin.esp|0xFORMID)", senses, key, value);
        }

        return sound;
    }

    RE::TESImageSpaceModifier* FindImod(const std::string& senses, const char* key, const std::string& name) {
        if (name.empty()) return nullptr;

        auto* imod = Find<RE::TESImageSpaceModifier>(name);
        if (!imod) logger::warn("Senses '{}': {} '{}' not found", senses, key, name);
        return imod;
    }

    float Num(const NumericValue& v) { return ConfigUtils::GetNumericValue(v); }

    void PlaySound(RE::BGSSoundDescriptorForm* sound, RE::Actor* actor) {
        auto* audio = RE::BSAudioManager::GetSingleton();
        if (!sound || !actor || !audio) return;

        RE::BSSoundHandle handle;

        if (audio->GetSoundHandle(handle, sound->soundDescriptor) && handle.IsValid()) {
            handle.SetObjectToFollow(actor->Get3D());
            handle.Play();
        }
    }

    void Trigger(RE::TESImageSpaceModifier* imod, float strength) {
        if (imod) RE::ImageSpaceModifierInstanceForm::Trigger(imod, strength, nullptr);
    }

    void Remove(RE::TESImageSpaceModifier* imod) {
        if (imod) RE::ImageSpaceModifierInstanceForm::Stop(imod);
    }

    void PlayOutro(const Def& def, RE::Actor* center) {
        PlaySound(def.outroSound, center);
        Trigger(def.outroImod, Num(def.imodStrength));
        Remove(def.mainImod);
        Remove(def.introImod);
    }

    void EnsureTick() {
        if (tickTask == 0) {
            tickTask = SchedulerManager::RegisterTask("Senses", Tick, TICK_INTERVAL, false);
        }
    }

    void StopTickIfIdle() {
        if (running.empty() && pendingOutros.empty() && tickTask != 0) {
            SchedulerManager::UnregisterTask(tickTask);
            tickTask = 0;
        }
    }

    // Intro -> Main (the Papyrus PopTo: main fades in, intro fades out).
    void EnterOn(Instance& s) {
        s.state = State::On;
        s.lastScan = Clock::time_point{};  // scan on the next tick

        if (s.visuals) {
            const float strength = Num(s.def->imodStrength);
            Trigger(s.def->mainImod, strength);
            Remove(s.def->introImod);
        }
    }

    // Which filters (bit i = filter i) this base form matches by keyword/form. Static: Globals are not part of it.
    std::uint32_t MatchMask(Instance& s, RE::TESBoundObject* base) {
        auto [it, inserted] = s.baseCache.try_emplace(base->GetFormID(), 0u);
        if (!inserted) return it->second;

        auto* kwForm = base->As<RE::BGSKeywordForm>();

        // An actor's base also counts the keywords of its race (what Papyrus' Actor.HasKeyword reports).
        RE::BGSKeywordForm* raceKwForm = nullptr;
        if (auto* npc = base->As<RE::TESNPC>()) {
            if (auto* race = npc->GetRace()) raceKwForm = race->As<RE::BGSKeywordForm>();
        }

        for (std::size_t i = 0; i < s.def->filters.size(); ++i) {
            const auto& f = s.def->filters[i];

            bool match = f.forms.contains(base->GetFormID());

            for (auto* kw : f.keywords) {
                if (match) break;
                match = (kwForm && kwForm->HasKeyword(kw)) || (raceKwForm && raceKwForm->HasKeyword(kw));
            }

            if (match) it->second |= (1u << i);
        }

        return it->second;
    }

    void Scan(Instance& s, RE::Actor* center) {
        auto* tes = RE::TES::GetSingleton();
        if (!tes) return;

        const auto begin = Clock::now();

        s.radii.clear();

        std::uint32_t enabled = 0;  // filters whose Global conditions hold right now
        float maxRadius = 0.0f;

        for (std::size_t i = 0; i < s.def->filters.size(); ++i) {
            const auto& f = s.def->filters[i];

            s.radii.push_back(Num(f.radius));

            bool ok = true;
            for (const auto& c : f.conditions) {
                const bool eq = c.global->value == c.value;
                if (c.notEqual ? eq : !eq) {
                    ok = false;
                    break;
                }
            }

            if (ok) {
                enabled |= (1u << i);
                maxRadius = std::max(maxRadius, s.radii.back());
            }
        }

        if (enabled == 0) {
            s.sensed.clear();
            return;
        }

        const auto origin = center->GetPosition();
        std::unordered_set<RE::FormID> seen;

        tes->ForEachReferenceInRange(center, maxRadius, [&](RE::TESObjectREFR* ref) {
            if (!ref || ref->IsDisabled() || ref->IsDeleted() || !ref->Is3DLoaded())
                return RE::BSContainer::ForEachResult::kContinue;

            auto* base = ref->GetBaseObject();
            if (!base) return RE::BSContainer::ForEachResult::kContinue;

            const auto mask = MatchMask(s, base) & enabled;  // a hash lookup after the first time
            if (mask == 0) return RE::BSContainer::ForEachResult::kContinue;

            const auto idx = static_cast<std::int8_t>(std::countr_zero(mask));  // first matching filter wins

            const float radius = s.radii[idx];
            if (origin.GetSquaredDistance(ref->GetPosition()) > radius * radius)
                return RE::BSContainer::ForEachResult::kContinue;

            seen.insert(ref->GetFormID());

            auto [it, inserted] = s.sensed.try_emplace(ref->GetFormID());
            if (inserted) {
                it->second.handle = ref->CreateRefHandle();
                it->second.filterIdx = idx;
                ref->ApplyEffectShader(s.def->filters[idx].shader, SHADER_DURATION);
                it->second.lastRefresh = Clock::now();
            } else if (it->second.filterIdx != idx) {
                // A Global changed: the same reference now belongs to another filter (the old shader just fades).
                it->second.filterIdx = idx;
                ref->ApplyEffectShader(s.def->filters[idx].shader, SHADER_DURATION);
                it->second.lastRefresh = Clock::now();
            }

            return RE::BSContainer::ForEachResult::kContinue;
        });

        std::erase_if(s.sensed, [&](const auto& kv) { return !seen.contains(kv.first); });

        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
        logger::debug("Senses '{}': scan took {} us, {} sensed refs, {} cached base forms", s.def->name, micros,
                      s.sensed.size(), s.baseCache.size());
    }

    // Keeps the shader alive on the already sensed refs; drops the ones that unloaded or left the radius.
    void Refresh(Instance& s, RE::Actor* center, Clock::time_point now) {
        const auto origin = center->GetPosition();

        for (auto it = s.sensed.begin(); it != s.sensed.end();) {
            auto ref = it->second.handle.get();

            if (!ref) {
                it = s.sensed.erase(it);
                continue;
            }

            const float radius =
                it->second.filterIdx < static_cast<std::int8_t>(s.radii.size()) ? s.radii[it->second.filterIdx] : 0.0f;

            if (origin.GetSquaredDistance(ref->GetPosition()) > radius * radius) {
                it = s.sensed.erase(it);
                continue;
            }

            if (now - it->second.lastRefresh > SHADER_REFRESH_INTERVAL) {
                ref->ApplyEffectShader(s.def->filters[it->second.filterIdx].shader, SHADER_DURATION);
                it->second.lastRefresh = now;
            }

            ++it;
        }
    }

    void Tick() {
        const auto now = Clock::now();

        std::erase_if(pendingOutros, [&](const PendingOutro& p) {
            if (now < p.end) return false;
            PlayOutro(*p.def, p.center.get().get());
            return true;
        });

        for (auto& [name, s] : running) {
            auto center = s.center.get();

            if (!center) continue;  // unloaded: it comes back when the actor does

            if (s.state == State::Intro) {
                if (now >= s.introEnd)
                    EnterOn(s);
                else
                    continue;
            }

            Refresh(s, center.get(), now);

            if (now - s.lastScan >= std::chrono::duration_cast<Clock::duration>(
                                        std::chrono::duration<float>(std::max(0.25f, Num(s.def->scanInterval))))) {
                Scan(s, center.get());
                s.lastScan = now;
            }
        }

        StopTickIfIdle();
    }

    void StartNow(RE::Actor* center, const std::string& name, bool silent) {
        const auto defIt = defs.find(name);
        if (defIt == defs.end()) {
            logger::warn("Senses '{}': no resolved definition, ignoring Start", name);
            return;
        }

                if (running.contains(name)) return;  // already on (or in its intro)

        if (!center) center = RE::PlayerCharacter::GetSingleton();
        if (!center) return;

        const auto& blockDef = defIt->second;
        if (!silent && blockDef->blockFilter && TriggerManager::ActorMatchesFilter(center, blockDef->blockFilter)) {
            if (center->IsPlayerRef() && !blockDef->failMessage.empty()) {
                AWANotification::NotificationManager::ShowCustom(blockDef->failMessage);
            }
            return;
        }

        std::erase_if(pendingOutros, [&](const PendingOutro& p) {
            if (p.def->name != name) return false;
            Remove(p.def->mainImod);
            return true;
        });

        auto& s = running[name];

        s.def = defIt->second;
        s.center = center->GetHandle();
        s.visuals = center->IsPlayerRef();

        if (silent || !s.visuals || !s.def->introImod) {
            EnterOn(s);
        } else {
            s.state = State::Intro;
            PlaySound(s.def->introSound, center);
            Trigger(s.def->introImod, Num(s.def->imodStrength));
            s.introEnd = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                            std::chrono::duration<float>(std::max(0.0f, Num(s.def->introDelay))));
        }

        EnsureTick();
        logger::info("Senses '{}' started", name);
    }

    void StopNow(const std::string& name) {
        auto it = running.find(name);
        if (it == running.end()) return;

        auto& s = it->second;

        if (s.visuals) {
            if (s.state == State::On) {
                const float outroDelay = Num(s.def->outroDelay);

                if (outroDelay > 0.0f) {
                    // Scan stops now (the shaders fade by themselves); the outro waits so imod and shader leave
                    // together.
                    pendingOutros.push_back({s.def, s.center,
                                             Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                                                std::chrono::duration<float>(outroDelay))});
                } else {
                    PlayOutro(*s.def, s.center.get().get());
                }
            } else {
                // Cancelled during the intro: no outro, just clean up.
                Remove(s.def->mainImod);
                Remove(s.def->introImod);
            }
        }

        // The shaders on the sensed refs fade out by themselves within SHADER_DURATION.
        running.erase(it);
        StopTickIfIdle();
        logger::info("Senses '{}' stopped", name);
    }
}

bool SensesManager::Exists(const std::string& name) {
    for (const auto& s : ConfigManager::GetSenses()) {
        if (s.name == name && !s.invalid) return true;
    }
    return false;
}

void SensesManager::Resolve() {
    std::unordered_map<std::string, std::shared_ptr<const Def>> fresh;

    for (auto config : ConfigManager::GetSenses()) {  // by value: ResolveNumericValue needs a mutable copy
        if (config.invalid || config.filters.empty()) {
            logger::warn("Senses '{}' is invalid or has no Filter=, skipping it", config.name);
            continue;
        }

        if (config.filters.size() > 32) {
            logger::warn("Senses '{}' has {} Filter= lines, the maximum is 32, skipping it", config.name,
                         config.filters.size());
            continue;
        }

        auto def = std::make_shared<Def>();
        def->name = config.name;

        bool ok = true;

        for (auto& f : config.filters) {
            ResolvedFilter rf;

            for (const auto& kwName : f.keywords) {
                auto* kw = Find<RE::BGSKeyword>(kwName);
                if (kw)
                    rf.keywords.push_back(kw);
                else {
                    logger::warn("Senses '{}': unknown Keyword '{}'", config.name, kwName);
                    ok = false;
                }
            }

            for (const auto& formName : f.forms) {
                auto* form = Find<RE::TESForm>(formName);
                if (form)
                    rf.forms.insert(form->GetFormID());
                else {
                    logger::warn("Senses '{}': unknown Form '{}'", config.name, formName);
                    ok = false;
                }
            }

            for (const auto& raw : f.conditions) {
                ResolvedFilter::Condition c;
                std::string globalName = raw;
                std::string valueStr = "1";

                if (auto p = raw.find("!="); p != std::string::npos) {
                    globalName = raw.substr(0, p);
                    valueStr = raw.substr(p + 2);
                    c.notEqual = true;
                } else if (auto q = raw.find("=="); q != std::string::npos) {
                    globalName = raw.substr(0, q);
                    valueStr = raw.substr(q + 2);
                }

                ConfigUtils::Trim(globalName);
                ConfigUtils::Trim(valueStr);

                c.global = Find<RE::TESGlobal>(globalName);
                if (!c.global) {
                    logger::warn("Senses '{}': unknown Global '{}' in a Filter condition", config.name, globalName);
                    ok = false;
                    continue;
                }

                try {
                    c.value = std::stof(valueStr);
                } catch (...) {
                    logger::warn("Senses '{}': invalid value '{}' in Filter condition '{}'", config.name, valueStr,
                                 raw);
                    ok = false;
                    continue;
                }

                rf.conditions.push_back(c);
            }

            rf.shader = Find<RE::TESEffectShader>(f.effectShader);
            if (!rf.shader) {
                logger::warn("Senses '{}': unknown EffectShader '{}'", config.name, f.effectShader);
                ok = false;
            }

            rf.radius = f.radius;
            ConfigUtils::ResolveNumericValue(rf.radius);
            def->filters.push_back(std::move(rf));
        }

        if (!config.blockConditions.formGroups.empty()) {
            def->blockFilter = TriggerManager::BuildActorFilter(config.blockConditions, config.name, "Block");
            if (!def->blockFilter) ok = false;  // an unresolvable Block= must not silently mean "never block"
        }

        def->failMessage = config.failMessage;

        if (!ok) continue;  // the unresolved terms were logged above

        def->introImod = FindImod(config.name, "IntroImod", config.introImod);
        def->mainImod = FindImod(config.name, "MainImod", config.mainImod);
        def->outroImod = FindImod(config.name, "OutroImod", config.outroImod);
        def->introSound = FindSound(config.name, "IntroSound", config.introSound);
        def->outroSound = FindSound(config.name, "OutroSound", config.outroSound);

        def->introDelay = config.introDelay;
        def->imodStrength = config.imodStrength;
        def->scanInterval = config.scanInterval;
        def->outroDelay = config.outroDelay;
        ConfigUtils::ResolveNumericValue(def->introDelay);
        ConfigUtils::ResolveNumericValue(def->imodStrength);
        ConfigUtils::ResolveNumericValue(def->scanInterval);
        ConfigUtils::ResolveNumericValue(def->outroDelay);

        fresh[def->name] = std::move(def);
    }

    defs = std::move(fresh);

    // Running Senses pick up the new definition (their caches belong to the old one).
    for (auto it = running.begin(); it != running.end();) {
        const auto defIt = defs.find(it->first);

        if (defIt == defs.end()) {
            const std::string name = it->first;
            ++it;
            StopNow(name);
            continue;
        }

        it->second.def = defIt->second;
        it->second.baseCache.clear();
        it->second.sensed.clear();
        it->second.lastScan = Clock::time_point{};
        ++it;
    }

    logger::info("Resolved {} senses definition(s)", defs.size());
}

void SensesManager::Start(RE::Actor* center, const std::string& name) {
    SKSE::GetTaskInterface()->AddTask([handle = center ? center->GetHandle() : RE::ActorHandle{}, name]() {
        StartNow(handle.get().get(), name, false);
    });
}

void SensesManager::Stop(RE::Actor* actor, const std::string& name) {
    SKSE::GetTaskInterface()->AddTask([handle = actor ? actor->GetHandle() : RE::ActorHandle{}, name]() {
        auto it = running.find(name);
        if (it == running.end()) return;

        auto* who = handle.get().get();
        if (who && it->second.center.get().get() != who) return;  // someone else's event

        StopNow(name);
    });
}

void SensesManager::Toggle(RE::Actor* center, const std::string& name) {
    SKSE::GetTaskInterface()->AddTask([handle = center ? center->GetHandle() : RE::ActorHandle{}, name]() {
        if (running.contains(name))
            StopNow(name);
        else
            StartNow(handle.get().get(), name, false);
    });
}

void SensesManager::ClearRuntimeState() {
    running.clear();
    pendingOutros.clear();
    pendingRestore.clear();

    if (tickTask != 0) {
        SchedulerManager::UnregisterTask(tickTask);
        tickTask = 0;
    }
}

void SensesManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
    if (running.empty()) return;

    if (!serialization->OpenRecord(recordType, version)) return;

    const auto count = static_cast<std::uint32_t>(running.size());
    if (!SerializationUtils::Write(serialization, count)) return;

    for (const auto& [name, s] : running) {
        if (!SerializationUtils::WriteString(serialization, name)) return;
    }
}

void SensesManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t) {
    std::uint32_t count = 0;
    if (!SerializationUtils::Read(serialization, count)) return;

    for (std::uint32_t i = 0; i < count; ++i) {
        std::string name;
        if (!SerializationUtils::ReadString(serialization, name)) return;
        pendingRestore.push_back(std::move(name));
    }
}

void SensesManager::RestoreAfterLoad() {
    auto names = std::move(pendingRestore);
    pendingRestore.clear();

    for (const auto& name : names) {
        SKSE::GetTaskInterface()->AddTask([name]() { StartNow(nullptr, name, true); });
    }
}