#include "AWANIFManager.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWASchedulerManager.h"

namespace logger = SKSE::log;

// =====================================================================
//  ENGINE ADAPTER
// =====================================================================
//
// Same convention as EcosystemManager: everything that touches the CommonLib in ways that vary between forks
// lives in this section. If a name doesn't compile on your CLib version, adjust it here; the rest of the file
// doesn't depend on engine details.
namespace Engine {

    template <class F>
    void ForEachGeometry(RE::NiAVObject* root, F&& fn) {
        if (!root) {
            return;
        }

        RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* geo) {
            if (geo) {
                fn(geo);
            }

            return RE::BSVisit::BSVisitControl::kContinue;
        });
    }

    // The geometry's lighting shader property (already in the fork's BSGeometry.h), or nullptr
    RE::BSLightingShaderProperty* GetLightingProperty(RE::BSGeometry* geo) { return geo->lightingShaderProp_cast(); }

    // The material lives in a shared cache (same CRC = same object, across ALL refs/NIFs). Editing a texture/alpha
    // on it directly would change everything using the same material, so it's cloned first. Same path NiOverride
    // uses: Create() + CopyMembers() + SetMaterial(new, true) ('true' = exclusive material, not deduplicated by
    // the cache).
    RE::BSLightingShaderMaterialBase* CloneMaterial(RE::BSLightingShaderProperty* prop) {
        auto* oldMat = static_cast<RE::BSLightingShaderMaterialBase*>(prop->material);

        if (!oldMat) {
            return nullptr;
        }

        logger::debug("[NifDebug] step: material->Create()");
        auto* newMat = static_cast<RE::BSLightingShaderMaterialBase*>(oldMat->Create());

        if (!newMat) {
            return nullptr;
        }

        logger::debug("[NifDebug] step: material->CopyMembers()");
        newMat->CopyMembers(oldMat);

        logger::debug("[NifDebug] step: property->SetMaterial()  (relocated function)");
        prop->SetMaterial(newMat, true);

        return static_cast<RE::BSLightingShaderMaterialBase*>(prop->material);
    }

    // Replaces the path of ONE texture: copies the current TextureSet (slot by slot), changes the slot, and tells the
    // material to reload. 'slot' = BSTextureSet::Texture enum index, in the order of the NIF's BSShaderTextureSet
    // (NifSkope): 0 diffuse, 1 normal, 2 glow/skin, 3 height, 4 environment, 5 env mask, 6 multilayer/inner,
    // 7 specular/backlight. If the texture doesn't change in game, look at the call order here: ClearTextures ->
    // SetTextureSet -> OnLoadTextureSet -> SetupGeometry.
    bool SetTexturePaths(RE::BSGeometry* geo, RE::BSLightingShaderProperty* prop, RE::BSLightingShaderMaterialBase* mat,
                         const std::vector<std::pair<int, std::string>>& changes) {
        auto* oldSet = mat->textureSet.get();

        logger::debug("[NifDebug] step: BSShaderTextureSet::Create()  (relocated function)");
        auto* newSet = RE::BSShaderTextureSet::Create();

        if (!newSet) {
            return false;
        }

        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(RE::BSTextureSet::Texture::kTotal); ++i) {
            const auto slot = static_cast<RE::BSTextureSet::Texture>(i);

            if (oldSet) {
                if (const char* path = oldSet->GetTexturePath(slot); path && *path) {
                    newSet->SetTexturePath(slot, path);
                }
            }
        }

        for (const auto& [slotIndex, path] : changes) {
            newSet->SetTexturePath(static_cast<RE::BSTextureSet::Texture>(slotIndex), path.c_str());
        }

        logger::debug("[NifDebug] step: material->ClearTextures()");
        mat->ClearTextures();

        // Direct assignment to the public member (same effect as BSLightingShaderMaterialBase::SetTextureSet, but
        // without depending on a function relocated by the Address Library).
        logger::debug("[NifDebug] step: material->textureSet = newSet");
        mat->textureSet = RE::NiPointer<RE::BSTextureSet>(newSet);

        logger::debug("[NifDebug] step: material->OnLoadTextureSet()");
        mat->OnLoadTextureSet(0, newSet);

        // BSLightingShaderProperty::InvalidateTextures() is NOT called: its Address Library ID in the fork is broken
        // ("Failed to find the id ... 5388393136") and crashes the game. OnLoadTextureSet() above already loads the new
        // textures into the material, and SetupGeometry() below redoes the shader setup.

        logger::debug("[NifDebug] step: property->SetupGeometry()");
        prop->SetupGeometry(geo);

        logger::debug("[NifDebug] step: textures ok");

        return true;
    }
}

namespace {
    // =================================================================
    //  STATE
    // =================================================================

    struct ResolvedNif {
        std::string name;

        std::unordered_set<RE::FormID> bases;   // Base=  (FormList already expanded)
        std::vector<RE::BGSKeyword*> keywords;  // Keyword= (OU)
        std::vector<std::string> shapes;        // Shape= lowercased, accepts '*'

        std::vector<std::pair<int, std::string>> textures;  // slot, already-normalized path

        bool hasAlpha = false;
        NumericValue alpha;

        bool hasAlphaBlend = false;
        bool alphaBlend = false;

        bool hasEmissiveColor = false;
        float emissiveR = 0.0f;
        float emissiveG = 0.0f;
        float emissiveB = 0.0f;

        bool hasEmissiveMultiple = false;
        NumericValue emissiveMultiple;

        bool hasFade = false;
        NumericValue fade;  // seconds
    };

    // Guards g_rules: ResolveConfig() (kDataLoaded/ReloadConfig) swaps it while 3D-load tasks read it.
    std::mutex g_mutex;
    std::vector<ResolvedNif> g_rules;
    bool g_installed = false;

    // =================================================================
    //  HELPERS
    // =================================================================

    std::string Lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        return s;
    }

    // '*' matches any run; without '*' = exact equality. All lowercase.
    bool WildcardMatch(std::string_view pattern, std::string_view text) {
        std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;

        while (t < text.size()) {
            if (p < pattern.size() && pattern[p] == '*') {
                star = p++;
                mark = t;
            } else if (p < pattern.size() && pattern[p] == text[t]) {
                ++p;
                ++t;
            } else if (star != std::string_view::npos) {
                p = star + 1;
                t = ++mark;
            } else {
                return false;
            }
        }

        while (p < pattern.size() && pattern[p] == '*') {
            ++p;
        }

        return p == pattern.size();
    }

    bool ShapeMatches(const ResolvedNif& rule, RE::BSGeometry* geo) {
        if (rule.shapes.empty()) {
            return true;
        }

        const char* raw = geo->name.c_str();

        if (!raw || !*raw) {
            return false;
        }

        const std::string name = Lower(raw);

        return std::any_of(rule.shapes.begin(), rule.shapes.end(),
                           [&](const std::string& pattern) { return WildcardMatch(pattern, name); });
    }

    // Makes the path start with "textures\" and use '\' (as the CK/NIF store it)
    std::string NormalizeTexturePath(std::string path) {
        std::replace(path.begin(), path.end(), '/', '\\');

        constexpr std::string_view prefix = "textures\\";

        if (Lower(path.substr(0, prefix.size())) != prefix) {
            path = std::string(prefix) + path;
        }

        return path;
    }

    bool RuleMatchesRef(const ResolvedNif& rule, RE::TESObjectREFR* ref) {
        auto* base = ref->GetBaseObject();

        if (!base) {
            return false;
        }

        if (rule.bases.contains(base->GetFormID())) {
            return true;
        }

        if (!rule.keywords.empty()) {
            if (auto* keywordForm = base->As<RE::BGSKeywordForm>()) {
                for (auto* keyword : rule.keywords) {
                    if (keyword && keywordForm->HasKeyword(keyword)) {
                        return true;
                    }
                }
            }
        }

        return false;
    }

    // =================================================================
    //  FADES
    // =================================================================
    // Fade= eases the emissive multiple/color and the alpha to their target instead of snapping. One entry per
    // (ref, shape), each channel on its own clock. g_fades is only touched on the main thread (apply tasks and the tick
    // task both run there), so it needs no lock. The Scheduler fires FadeTick on its own thread; FadeTick only hops to
    // the main thread when there is something to animate.

    struct ScalarFade {
        bool active = false;
        float from = 0.0f;
        float to = 0.0f;
        float duration = 0.0f;
        float elapsed = 0.0f;
    };

    struct ColorFade {
        bool active = false;
        float from[3] = {};
        float to[3] = {};
        float duration = 0.0f;
        float elapsed = 0.0f;
    };

    struct ActiveFade {
        RE::ObjectRefHandle handle;
        RE::FormID formID = 0;
        std::string shape;  // lowercased exact shape name

        ScalarFade emissiveMult;
        ScalarFade alpha;
        ColorFade emissiveColor;
    };

    constexpr auto kFadeTickInterval = std::chrono::milliseconds(16);

    std::vector<ActiveFade> g_fades;                   // main thread only
    std::chrono::steady_clock::time_point g_lastTick;  // main thread only
    std::atomic<bool> g_fadesActive{false};            // set on the main thread, read by FadeTick
    std::atomic<bool> g_tickPending{false};            // a tick task is already queued

    // Smoothstep: eases in and out so the change neither starts nor stops abruptly.
    float Ease(float t) { return t * t * (3.0f - 2.0f * t); }

    ActiveFade* FindFade(RE::FormID formID, const std::string& shape) {
        for (auto& fade : g_fades) {
            if (fade.formID == formID && fade.shape == shape) {
                return &fade;
            }
        }

        return nullptr;
    }

    ActiveFade& EnsureFade(RE::TESObjectREFR* ref, const std::string& shape) {
        if (auto* existing = FindFade(ref->GetFormID(), shape)) {
            return *existing;
        }

        if (g_fades.empty()) {
            g_lastTick = std::chrono::steady_clock::now();  // so the first step doesn't see a stale delta
        }

        auto& fade = g_fades.emplace_back();

        fade.handle = ref->CreateRefHandle();
        fade.formID = ref->GetFormID();
        fade.shape = shape;

        return fade;
    }

    // Returns true when the caller must write 'target' right now (no fade); false when a fade took over the channel.
    // An instant write also cancels a fade already running on that channel.
    bool DriveScalar(RE::TESObjectREFR* ref, const std::string& shape, ScalarFade ActiveFade::* channel, float current,
                     float target, float seconds) {
        auto* existing = FindFade(ref->GetFormID(), shape);

        if (seconds <= 0.0f || shape.empty() || current == target) {
            if (existing) {
                (existing->*channel).active = false;
            }

            return true;
        }

        auto& fade = existing ? *existing : EnsureFade(ref, shape);

        fade.*channel = ScalarFade{true, current, target, seconds, 0.0f};

        g_fadesActive = true;

        return false;
    }

    bool DriveColor(RE::TESObjectREFR* ref, const std::string& shape, const float (&current)[3],
                    const float (&target)[3], float seconds) {
        auto* existing = FindFade(ref->GetFormID(), shape);

        const bool same = current[0] == target[0] && current[1] == target[1] && current[2] == target[2];

        if (seconds <= 0.0f || shape.empty() || same) {
            if (existing) {
                existing->emissiveColor.active = false;
            }

            return true;
        }

        auto& fade = existing ? *existing : EnsureFade(ref, shape);

        fade.emissiveColor.active = true;
        fade.emissiveColor.duration = seconds;
        fade.emissiveColor.elapsed = 0.0f;

        for (int i = 0; i < 3; ++i) {
            fade.emissiveColor.from[i] = current[i];
            fade.emissiveColor.to[i] = target[i];
        }

        g_fadesActive = true;

        return false;
    }

    // Advances one channel and returns its value now.
    float StepScalar(ScalarFade& channel, float dt) {
        channel.elapsed += dt;

        const float t = std::min(channel.elapsed / channel.duration, 1.0f);

        if (t >= 1.0f) {
            channel.active = false;
        }

        return channel.from + (channel.to - channel.from) * Ease(t);
    }

    RE::BSGeometry* FindGeometry(RE::NiAVObject* root, const std::string& lowerName) {
        RE::BSGeometry* found = nullptr;

        Engine::ForEachGeometry(root, [&](RE::BSGeometry* geo) {
            if (!found && geo->name.c_str() && Lower(geo->name.c_str()) == lowerName) {
                found = geo;
            }
        });

        return found;
    }

    // false = nothing left to animate on this entry (finished, or the ref/3D/shape is gone)
    bool StepFade(ActiveFade& fade, float dt) {
        auto refPtr = fade.handle.get();

        if (!refPtr) {
            return false;
        }

        auto* root = refPtr->Get3D();

        if (!root) {
            return false;
        }

        auto* geo = FindGeometry(root, fade.shape);
        auto* prop = geo ? Engine::GetLightingProperty(geo) : nullptr;

        if (!prop) {
            return false;
        }

        if (fade.emissiveMult.active) {
            prop->emissiveMult = StepScalar(fade.emissiveMult, dt);
        }

        if (fade.emissiveColor.active && prop->emissiveColor) {
            auto& color = fade.emissiveColor;

            color.elapsed += dt;

            const float t = std::min(color.elapsed / color.duration, 1.0f);
            const float e = Ease(t);

            prop->emissiveColor->red = color.from[0] + (color.to[0] - color.from[0]) * e;
            prop->emissiveColor->green = color.from[1] + (color.to[1] - color.from[1]) * e;
            prop->emissiveColor->blue = color.from[2] + (color.to[2] - color.from[2]) * e;

            if (t >= 1.0f) {
                color.active = false;
            }
        } else {
            fade.emissiveColor.active = false;
        }

        if (fade.alpha.active) {
            prop->SetMaterialAlpha(std::clamp(StepScalar(fade.alpha, dt), 0.0f, 1.0f));
        }

        return fade.emissiveMult.active || fade.emissiveColor.active || fade.alpha.active;
    }

    // Main thread.
    void TickFadesOnMainThread() {
        g_tickPending = false;

        const auto now = std::chrono::steady_clock::now();

        // clamped so a hitch (or a long pause) doesn't skip the fade
        const float dt = std::clamp(std::chrono::duration<float>(now - g_lastTick).count(), 0.0f, 0.1f);

        g_lastTick = now;

        std::erase_if(g_fades, [&](ActiveFade& fade) { return !StepFade(fade, dt); });

        g_fadesActive = !g_fades.empty();
    }

    // Scheduler thread.
    void FadeTick() {
        if (!g_fadesActive.load() || g_tickPending.exchange(true)) {
            return;
        }

        auto* tasks = SKSE::GetTaskInterface();

        if (!tasks) {
            g_tickPending = false;
            return;
        }

        tasks->AddTask(TickFadesOnMainThread);
    }

    // =================================================================
    //  APPLY
    // =================================================================

    void ApplyRuleToGeometry(const ResolvedNif& rule, RE::TESObjectREFR* ref, RE::BSGeometry* geo) {
        auto* prop = Engine::GetLightingProperty(geo);

        if (!prop || !prop->material) {
            return;
        }

        // AlphaBlend= touches the GEOMETRY's NiAlphaProperty (not the shader property). It only toggles a
        // NiAlphaProperty the shape ALREADY has; creating one from scratch isn't supported (no constructor exposed by
        // the CLib): it logs and moves on.
        if (rule.hasAlphaBlend) {
            if (auto* alphaProp = geo->GetGeometryRuntimeData().alphaProperty.get()) {
                alphaProp->SetAlphaBlending(rule.alphaBlend);

                if (rule.alphaBlend) {
                    alphaProp->SetSrcBlendMode(RE::NiAlphaProperty::AlphaFunction::kSrcAlpha);
                    alphaProp->SetDestBlendMode(RE::NiAlphaProperty::AlphaFunction::kInvSrcAlpha);
                }
            } else {
                logger::warn("Nif '{}': shape '{}' has no NiAlphaProperty -- AlphaBlend ignored", rule.name,
                             geo->name.c_str());
            }
        }

        const std::string shape = geo->name.c_str() ? Lower(geo->name.c_str()) : std::string{};
        const float fadeSeconds = rule.hasFade ? std::max(0.0f, ConfigUtils::GetNumericValue(rule.fade)) : 0.0f;
        const bool needsMaterialEdit = !rule.textures.empty() || rule.hasAlpha;

        // Emissive Color/Multiple live on the shader property ITSELF (not on the material), so they need no clone: only
        // the NIF loaded in this instance sees the change.
        if (rule.hasEmissiveColor) {
            if (prop->emissiveColor) {
                const float target[3] = {rule.emissiveR, rule.emissiveG, rule.emissiveB};
                const float current[3] = {prop->emissiveColor->red, prop->emissiveColor->green,
                                          prop->emissiveColor->blue};

                if (DriveColor(ref, shape, current, target, fadeSeconds)) {
                    prop->emissiveColor->red = target[0];
                    prop->emissiveColor->green = target[1];
                    prop->emissiveColor->blue = target[2];
                }
            } else {
                logger::warn("Nif '{}': shape '{}' has no emissiveColor allocated -- color ignored", rule.name,
                             geo->name.c_str());
            }
        }

        if (rule.hasEmissiveMultiple) {
            const float oldValue = prop->emissiveMult;
            const float target = ConfigUtils::GetNumericValue(rule.emissiveMultiple);

            if (DriveScalar(ref, shape, &ActiveFade::emissiveMult, oldValue, target, fadeSeconds)) {
                prop->emissiveMult = target;
            }

            logger::debug("Nif '{}': shape '{}' emissiveMult {} -> {} (fade {}s)", rule.name, geo->name.c_str(),
                          oldValue, target, fadeSeconds);
        }

        if (!needsMaterialEdit) {
            return;
        }

        auto* mat = Engine::CloneMaterial(prop);

        if (!mat) {
            logger::warn("Nif '{}': could not clone the material of shape '{}'", rule.name, geo->name.c_str());
            return;
        }

        if (rule.hasAlpha) {
            const float target = std::clamp(ConfigUtils::GetNumericValue(rule.alpha), 0.0f, 1.0f);

            // read AFTER the clone: the clone copies the current alpha, and the fade then drives the unique material
            if (DriveScalar(ref, shape, &ActiveFade::alpha, prop->QMaterialAlpha(), target, fadeSeconds)) {
                prop->SetMaterialAlpha(target);
            }
        }

        if (!rule.textures.empty()) {
            Engine::SetTexturePaths(geo, prop, mat, rule.textures);
        }
    }

    // The 3D must already be valid -- called only on the main thread.
    void ApplyRuleOnMainThread(RE::TESObjectREFR* ref, const ResolvedNif& rule) {
        auto* root = ref->Get3D();

        if (!root) {
            logger::warn("Nif '{}': ref {:08X} has no 3D loaded, nothing applied", rule.name, ref->GetFormID());
            return;
        }

        std::size_t touched = 0;
        std::string allShapes;

        Engine::ForEachGeometry(root, [&](RE::BSGeometry* geo) {
            allShapes += std::string(allShapes.empty() ? "" : ", ") + (geo->name.c_str() ? geo->name.c_str() : "?");

            if (!ShapeMatches(rule, geo)) {
                return;
            }

            ApplyRuleToGeometry(rule, ref, geo);
            ++touched;
        });

        if (touched == 0) {
            logger::warn("Nif '{}': no shape matched on {:08X}. Shapes in this 3D: [{}]", rule.name, ref->GetFormID(),
                         allShapes);
        } else {
            logger::debug("Nif '{}' applied on {:08X} ({} shape(s))", rule.name, ref->GetFormID(), touched);
        }
    }

    void ApplyOnMainThread(RE::ObjectRefHandle handle, std::string onlyRule) {
        auto refPtr = handle.get();

        if (!refPtr) {
            return;
        }

        // copy the rules that apply: ResolveConfig() can swap g_rules at any time
        std::vector<ResolvedNif> toApply;

        {
            std::scoped_lock lock(g_mutex);

            for (const auto& rule : g_rules) {
                if (onlyRule.empty() ? RuleMatchesRef(rule, refPtr.get()) : (Lower(rule.name) == Lower(onlyRule))) {
                    toApply.push_back(rule);
                }
            }
        }

        for (const auto& rule : toApply) {
            ApplyRuleOnMainThread(refPtr.get(), rule);
        }
    }

    void QueueApply(RE::TESObjectREFR* ref, std::string onlyRule) {
        if (!ref) {
            return;
        }

        auto* tasks = SKSE::GetTaskInterface();

        if (!tasks) {
            return;
        }

        const auto handle = ref->CreateRefHandle();

        tasks->AddTask([handle, onlyRule = std::move(onlyRule)]() { ApplyOnMainThread(handle, onlyRule); });
    }

    // =================================================================
    //  HOOK  (Load3D)
    // =================================================================
    // Hooks Load3D (vtable index 0x6A of TESObjectREFR/Character, SE/AE 1.5.97 / 1.6.x). With another fork, check the
    // index in RE/T/TESObjectREFR.h ("Load3D").
    template <class T>
    struct Load3DHook {
        static RE::NiAVObject* Thunk(T* self, bool backgroundLoading) {
            auto* result = _orig(self, backgroundLoading);

            // Don't touch the 3D in here (it's still being assembled): defer to the next main-thread task.
            if (result) {
                QueueApply(self, {});
            }

            return result;
        }

        static inline REL::Relocation<decltype(Thunk)> _orig;

        static void Install() {
            REL::Relocation<std::uintptr_t> vtbl{T::VTABLE[0]};

            _orig = vtbl.write_vfunc(0x6A, Thunk);
        }
    };
}

// =====================================================================
//  API
// =====================================================================

void NifManager::ResolveConfig() {
    std::vector<ResolvedNif> resolved;

    for (const auto& cfg : ConfigManager::GetNifs()) {
        ResolvedNif rule;

        rule.name = cfg.name;

        for (const auto& token : cfg.bases) {
            auto* form = FormUtils::LookupRef<RE::TESForm>(token);

            if (!form) {
                ConfigLog::Get()->warn("Nif '{}': Base='{}' did not resolve to any form", cfg.name, token);
                continue;
            }

            // A FormList enters expanded (recursive, with a depth limit)
            std::function<void(RE::TESForm*, int)> collect = [&](RE::TESForm* f, int depth) {
                if (!f || depth > 8) {
                    return;
                }

                if (auto* list = f->As<RE::BGSListForm>()) {
                    list->ForEachForm([&](RE::TESForm* entry) {
                        collect(entry, depth + 1);

                        return RE::BSContainer::ForEachResult::kContinue;
                    });

                    return;
                }

                rule.bases.insert(f->GetFormID());
            };

            collect(form, 0);
        }

        for (const auto& token : cfg.keywords) {
            if (auto* keyword = FormUtils::LookupRef<RE::BGSKeyword>(token)) {
                rule.keywords.push_back(keyword);
            } else {
                ConfigLog::Get()->warn("Nif '{}': Keyword='{}' did not resolve", cfg.name, token);
            }
        }

        if (rule.bases.empty() && rule.keywords.empty()) {
            ConfigLog::Get()->info("Nif '{}': no valid Base=/Keyword= -- only usable via ApplyRuleToRef()", cfg.name);
        }

        for (const auto& shape : cfg.shapes) {
            rule.shapes.push_back(Lower(shape));
        }

        for (const auto& tex : cfg.textures) {
            rule.textures.emplace_back(tex.slot, NormalizeTexturePath(tex.path));
        }

        rule.hasAlpha = cfg.hasAlpha;
        rule.alpha = cfg.alpha;
        ConfigUtils::ResolveNumericValue(rule.alpha);

        rule.hasAlphaBlend = cfg.hasAlphaBlend;
        rule.alphaBlend = cfg.alphaBlend;

        rule.hasEmissiveColor = cfg.hasEmissiveColor;
        rule.emissiveR = cfg.emissiveR;
        rule.emissiveG = cfg.emissiveG;
        rule.emissiveB = cfg.emissiveB;

        rule.hasEmissiveMultiple = cfg.hasEmissiveMultiple;
        rule.emissiveMultiple = cfg.emissiveMultiple;
        ConfigUtils::ResolveNumericValue(rule.emissiveMultiple);

        rule.hasFade = cfg.hasFade;
        rule.fade = cfg.fade;
        ConfigUtils::ResolveNumericValue(rule.fade);

        resolved.push_back(std::move(rule));
    }

    const auto ruleCount = resolved.size();

    {
        std::scoped_lock lock(g_mutex);
        g_rules = std::move(resolved);
    }

    ConfigLog::Get()->info("NifManager: {} rule(s) resolved", ruleCount);
}

void NifManager::Install() {
    if (g_installed) {
        logger::warn("NifManager already installed!");
        return;
    }

    g_installed = true;

    SchedulerManager::RegisterTask("NifManagerFadeTick", FadeTick, kFadeTickInterval, false);

    Load3DHook<RE::TESObjectREFR>::Install();
    Load3DHook<RE::Character>::Install();

    logger::info("NifManager installed");
}

void NifManager::ApplyToRef(RE::TESObjectREFR* ref) { QueueApply(ref, {}); }

bool NifManager::ApplyRuleToRef(RE::TESObjectREFR* ref, const std::string& ruleName) {
    if (!ref || !ref->Get3D()) {
        logger::warn("ApplyRuleToRef('{}'): null ref or no 3D", ruleName);
        return false;
    }

    {
        std::scoped_lock lock(g_mutex);

        const bool exists = std::any_of(g_rules.begin(), g_rules.end(),
                                        [&](const ResolvedNif& r) { return Lower(r.name) == Lower(ruleName); });

        if (!exists) {
            logger::warn("ApplyRuleToRef: rule '{}' does not exist in g_rules (did ResolveConfig run?)", ruleName);
            return false;
        }
    }

    QueueApply(ref, ruleName);

    return true;
}