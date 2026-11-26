// StuckActorFix: an F4SE plugin (no .esp needed) for the vanilla bug where an
// NPC killed while paralyzed (pulse/stun weapons, paralysis crits) or frozen
// (cryo weapons, mines, grenades) respawns after a cell reset lying limp,
// alive and hostile but unresponsive.
//
// The leftover is the Paralysis actor value (000002F2) and, for cryo, a
// collapsed AnimationMult (000002D2).
//
// One rule decides everything: a value is "stuck" when it is set but NO
// active effect on the actor accounts for it. A value that a running stun or
// freeze effect is holding is never touched, so the plugin cannot unbalance
// the game's own bookkeeping, and NPCs that a mod keeps paralyzed with an
// effect are left alone. Stuck values are removed exactly (base and each
// modifier), never counter-offset.
//
// The rule is applied:
//  - when an actor finishes dying (its corpse),
//  - when an actor's 3D loads (this is where a broken respawn shows up),
//  - a few seconds later again while an effect was still attached,
//  - optionally right after the game revives an actor (Resurrect hook, off by
//    default: it replaces one entry of the game's Actor function table).

#include "PCH.h"

#include <RE/Bethesda/Events.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace
{
    constexpr char kPluginName[] = "StuckActorFix";

    // Settings (Data/F4SE/Plugins/StuckActorFix.ini).
    struct Settings
    {
        bool cleanCorpses{ true };
        bool resurrectHook{ false };
        bool repairLiving{ true };
        bool fixAnimationMult{ true };
        bool resetRepairedActors{ true };
        bool verboseLog{ false };
    } g_settings;

    // A living actor whose AnimationMult is below this (with a normal base
    // value) is treated as frozen solid. Cryo slows never go this low.
    constexpr float kFrozenAnimMultBelow = 0.2F;

    std::atomic_uint32_t g_corpsesCleaned{ 0 };
    std::atomic_uint32_t g_actorsRepaired{ 0 };

    [[nodiscard]] constexpr std::uint32_t PackVersion(std::uint32_t a_major, std::uint32_t a_minor, std::uint32_t a_patch) noexcept
    {
        return ((a_major & 0xFF) << 24) | ((a_minor & 0xFF) << 16) | ((a_patch & 0xFFF) << 4);
    }

    constexpr F4SE::PluginVersionData MakeVersionData() noexcept
    {
        F4SE::PluginVersionData data{};
        data.pluginVersion = PackVersion(1, 2, 1);
        for (std::size_t i = 0; i < sizeof(kPluginName) - 1 && i < sizeof(data.name) - 1; ++i) {
            data.name[i] = kPluginName[i];
        }
        data.addressIndependence = F4SE::PluginVersionData::kAddressIndependence_AddressLibrary_1_11_137;
        data.structureIndependence = F4SE::PluginVersionData::kStructureIndependence_1_11_137Layout;
        return data;
    }

    bool InitializeLogger()
    {
        const auto logDirectory = logger::log_directory();
        if (!logDirectory) {
            return false;
        }
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*logDirectory / "StuckActorFix.log").string(), true);
        auto log = std::make_shared<spdlog::logger>("stuck-actor-fix", std::move(sink));
        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%H:%M:%S.%e] [%^%l%$] %v");
        return true;
    }

    [[nodiscard]] bool ParseBool(std::string a_value, bool a_fallback)
    {
        const auto end = a_value.find_first_of(" \t;#\r");
        a_value = a_value.substr(0, end);
        if (a_value == "1" || a_value == "true" || a_value == "True") {
            return true;
        }
        if (a_value == "0" || a_value == "false" || a_value == "False") {
            return false;
        }
        return a_fallback;
    }

    void LoadSettings()
    {
        const auto path = std::filesystem::current_path() / "Data" / "F4SE" / "Plugins" / "StuckActorFix.ini";
        try {
            std::ifstream input(path);
            std::string line;
            while (input && std::getline(input, line)) {
                if (line.size() >= 3 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) {
                    line.erase(0, 3);
                }
                const auto first = line.find_first_not_of(" \t");
                if (first == std::string::npos || line[first] == ';' || line[first] == '#' || line[first] == '[') {
                    continue;
                }
                const auto equals = line.find('=', first);
                if (equals == std::string::npos) {
                    continue;
                }
                auto key = line.substr(first, equals - first);
                key.erase(key.find_last_not_of(" \t") + 1);
                auto value = line.substr(equals + 1);
                value.erase(0, value.find_first_not_of(" \t"));

                if (key == "CleanCorpses") {
                    g_settings.cleanCorpses = ParseBool(value, g_settings.cleanCorpses);
                } else if (key == "ResurrectHook") {
                    g_settings.resurrectHook = ParseBool(value, g_settings.resurrectHook);
                } else if (key == "RepairLivingActors") {
                    g_settings.repairLiving = ParseBool(value, g_settings.repairLiving);
                } else if (key == "FixAnimationMult") {
                    g_settings.fixAnimationMult = ParseBool(value, g_settings.fixAnimationMult);
                } else if (key == "ResetRepairedActors") {
                    g_settings.resetRepairedActors = ParseBool(value, g_settings.resetRepairedActors);
                } else if (key == "VerboseLog") {
                    g_settings.verboseLog = ParseBool(value, g_settings.verboseLog);
                }
            }
        } catch (const std::exception& e) {
            spdlog::warn("Could not read StuckActorFix.ini, using defaults: {}", e.what());
        }
    }

    constexpr std::array kModifiers{
        RE::ACTOR_VALUE_MODIFIER::Perm,
        RE::ACTOR_VALUE_MODIFIER::Temp,
        RE::ACTOR_VALUE_MODIFIER::Damage,
    };

    // Removes every contribution to Paralysis (base and all modifiers). Only
    // called when no running effect accounts for the value.
    bool ClearParalysis(RE::Actor& a_actor, const RE::ActorValueInfo& a_paralysis)
    {
        if (a_actor.GetActorValue(a_paralysis) == 0.0F &&
            a_actor.GetBaseActorValue(a_paralysis) == 0.0F) {
            return false;
        }
        if (a_actor.GetBaseActorValue(a_paralysis) != 0.0F) {
            a_actor.SetBaseActorValue(a_paralysis, 0.0F);
        }
        for (const auto modifier : kModifiers) {
            const auto amount = a_actor.GetModifier(modifier, a_paralysis);
            if (amount != 0.0F) {
                a_actor.ModActorValue(modifier, a_paralysis, -amount);
            }
        }
        return true;
    }

    [[nodiscard]] bool IsFrozenSolid(RE::Actor& a_actor, const RE::ActorValueInfo& a_animMult)
    {
        return a_actor.GetBaseActorValue(a_animMult) >= 0.5F &&
               a_actor.GetActorValue(a_animMult) < kFrozenAnimMultBelow;
    }

    // Removes only the negative temporary/damage modifiers that collapsed
    // AnimationMult. Permanent modifiers (perks, mods) are left alone.
    bool ClearFrozenAnimationMult(RE::Actor& a_actor, const RE::ActorValueInfo& a_animMult)
    {
        if (!IsFrozenSolid(a_actor, a_animMult)) {
            return false;
        }
        bool changed = false;
        for (const auto modifier : { RE::ACTOR_VALUE_MODIFIER::Temp, RE::ACTOR_VALUE_MODIFIER::Damage }) {
            const auto amount = a_actor.GetModifier(modifier, a_animMult);
            if (amount < 0.0F) {
                a_actor.ModActorValue(modifier, a_animMult, -amount);
                changed = true;
            }
        }
        return changed;
    }

    [[nodiscard]] std::string Describe(RE::Actor& a_actor)
    {
        const auto* base = a_actor.GetObjectReference();
        const auto name = base ? RE::TESFullName::GetFullName(*base) : std::string_view{};
        return fmt::format("{} [{:08X}]", name.empty() ? "<unnamed>"sv : name, a_actor.GetFormID());
    }

    // ---- the rule: which effects account for a value --------------------

    struct EffectScan
    {
        bool any{ false };   // an effect that touches the value is attached (in any state)
        bool live{ false };  // ... and it is currently applied
    };

    [[nodiscard]] EffectScan ScanEffects(RE::Actor& a_actor, const RE::ActorValueInfo& a_value, bool a_paralysis)
    {
        EffectScan scan;
        auto* list = static_cast<RE::MagicTarget&>(a_actor).GetActiveEffectList();
        if (!list) {
            return scan;
        }
        for (const auto& entry : list->data) {
            const auto* effect = entry.get();
            const auto* setting = effect && effect->effect ? effect->effect->effectSetting : nullptr;
            if (!setting) {
                continue;
            }
            const auto& data = setting->data;
            const bool touches =
                data.primaryAV == std::addressof(a_value) ||
                data.secondaryAV == std::addressof(a_value) ||
                (a_paralysis && data.archetype.get() == RE::EffectArchetypes::ArchetypeID::kParalyze);
            if (!touches) {
                continue;
            }
            scan.any = true;
            if (!effect->flags.any(RE::ActiveEffect::Flags::kInactive) &&
                !effect->flags.any(RE::ActiveEffect::Flags::kDispelled)) {
                scan.live = true;
            }
        }
        return scan;
    }

    // ---- work queue ------------------------------------------------------

    enum class Origin : std::uint8_t
    {
        kDeath,
        kLoaded,
        kResurrect,
    };

    [[nodiscard]] constexpr const char* Name(Origin a_origin) noexcept
    {
        switch (a_origin) {
        case Origin::kDeath:
            return "on death";
        case Origin::kLoaded:
            return "on load";
        default:
            return "on resurrect";
        }
    }

    // Later re-checks of an actor that still had an effect attached.
    constexpr std::array kRecheckSeconds{ 2, 6, 15 };
    constexpr std::size_t kMaxPending = 256;

    struct Pending
    {
        std::uint32_t formID{ 0 };
        Origin origin{ Origin::kLoaded };
        std::uint8_t step{ 0 };
        std::uint32_t generation{ 0 };
        std::chrono::steady_clock::time_point due{};
    };

    std::mutex g_pendingMutex;
    std::vector<Pending> g_pending;
    bool g_tickerRunning{ false };            // guarded by g_pendingMutex
    std::atomic_uint32_t g_generation{ 0 };   // bumped on load/new game: drops queued work

    void QueueCheck(std::uint32_t a_formID, Origin a_origin, std::uint8_t a_step);

    // Sleeps while re-checks are waiting and hands due ones to the main thread.
    // Exits when nothing is waiting.
    void TickerThread()
    {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::vector<Pending> due;
            {
                const std::scoped_lock lock(g_pendingMutex);
                const auto now = std::chrono::steady_clock::now();
                const auto generation = g_generation.load();
                for (auto it = g_pending.begin(); it != g_pending.end();) {
                    if (it->generation != generation) {
                        it = g_pending.erase(it);
                    } else if (it->due <= now) {
                        due.push_back(*it);
                        it = g_pending.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (g_pending.empty() && due.empty()) {
                    g_tickerRunning = false;
                    return;
                }
            }
            for (const auto& item : due) {
                QueueCheck(item.formID, item.origin, static_cast<std::uint8_t>(item.step + 1));
            }
        }
    }

    void ScheduleRecheck(std::uint32_t a_formID, Origin a_origin, std::uint8_t a_step)
    {
        if (a_step >= kRecheckSeconds.size()) {
            return;
        }
        bool start = false;
        {
            const std::scoped_lock lock(g_pendingMutex);
            for (const auto& item : g_pending) {
                if (item.formID == a_formID) {
                    return;  // already waiting
                }
            }
            if (g_pending.size() >= kMaxPending) {
                return;
            }
            Pending item;
            item.formID = a_formID;
            item.origin = a_origin;
            item.step = a_step;
            item.generation = g_generation.load();
            item.due = std::chrono::steady_clock::now() + std::chrono::seconds(kRecheckSeconds[a_step]);
            g_pending.push_back(item);
            if (!g_tickerRunning) {
                g_tickerRunning = true;
                start = true;
            }
        }
        if (start) {
            std::thread(TickerThread).detach();
        }
    }

    // A living actor is disabled/enabled at most once per cooldown, so a value
    // that something keeps setting can never cause a reset loop.
    constexpr auto kResetCooldown = std::chrono::minutes(2);
    std::unordered_map<std::uint32_t, std::chrono::steady_clock::time_point> g_lastReset;  // main thread only

    [[nodiscard]] bool MayReset(std::uint32_t a_formID)
    {
        const auto now = std::chrono::steady_clock::now();
        if (g_lastReset.size() > 512) {
            std::erase_if(g_lastReset, [now](const auto& a_item) { return now - a_item.second > kResetCooldown; });
        }
        const auto [it, inserted] = g_lastReset.try_emplace(a_formID, now);
        if (inserted) {
            return true;
        }
        if (now - it->second > kResetCooldown) {
            it->second = now;
            return true;
        }
        return false;
    }

    std::atomic_uint32_t g_resurrectCalls{ 0 };
    std::atomic_bool g_hookInstalled{ false };

    // ---- the check (main thread) -------------------------------------------

    void CheckActor(RE::Actor& a_actor, Origin a_origin, std::uint8_t a_step)
    {
        if (a_actor.IsDeleted()) {
            return;
        }
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (player && static_cast<RE::TESObjectREFR*>(std::addressof(a_actor)) == static_cast<RE::TESObjectREFR*>(player)) {
            return;
        }
        auto* values = RE::ActorValue::GetSingleton();
        if (!values || !values->paralysis || !values->animationMult) {
            return;
        }
        const auto& paralysis = *values->paralysis;
        const auto& animMult = *values->animationMult;
        const auto formID = a_actor.GetFormID();

        if (a_origin == Origin::kResurrect && a_step == 0) {
            const auto calls = g_resurrectCalls.fetch_add(1) + 1;
            if (calls <= 3 || g_settings.verboseLog) {
                // Shows in the log that respawns really go through the hook.
                spdlog::info("Resurrect hook fired for {}.", Describe(a_actor));
            }
        }

        const bool dead = a_actor.IsDead(false);
        if (dead && !g_settings.cleanCorpses) {
            return;
        }
        if (!dead && !g_settings.repairLiving && a_origin != Origin::kResurrect) {
            return;
        }

        const auto paralysisBefore = a_actor.GetActorValue(paralysis);
        const auto animBefore = a_actor.GetActorValue(animMult);
        // Only a value above zero paralyzes. A negative value does not make an actor limp
        // (the 1.2.0 field log showed two creatures from a mod carrying -1 and being reset for it).
        const bool paralysisSet = paralysisBefore > 0.0F;
        const auto paralysisScan = ScanEffects(a_actor, paralysis, true);

        bool paralysisCleared = false;
        if (paralysisSet && !paralysisScan.live) {
            paralysisCleared = ClearParalysis(a_actor, paralysis);
        }

        bool animCleared = false;
        bool frozenByEffect = false;
        if (g_settings.fixAnimationMult && IsFrozenSolid(a_actor, animMult)) {
            if (ScanEffects(a_actor, animMult, false).live) {
                frozenByEffect = true;
            } else {
                animCleared = ClearFrozenAnimationMult(a_actor, animMult);
            }
        }

        // While an effect is still attached the value can change again when it
        // ends, so look again a little later.
        if (paralysisScan.any || frozenByEffect) {
            ScheduleRecheck(formID, a_origin, a_step);
        }

        if (!paralysisCleared && !animCleared) {
            if (g_settings.verboseLog && (paralysisSet || frozenByEffect)) {
                spdlog::info("Left alone {} ({}{}): paralysis {} is held by a running effect{}.",
                    Describe(a_actor), Name(a_origin), a_step ? ", re-check" : "",
                    paralysisBefore, frozenByEffect ? ", frozen by a running effect" : "");
            }
            return;
        }

        if (dead) {
            ++g_corpsesCleaned;
            if (g_settings.verboseLog || a_origin != Origin::kDeath) {
                spdlog::info("Cleaned corpse {} ({}{}): paralysis {} -> {}{}.",
                    Describe(a_actor), Name(a_origin), a_step ? ", re-check" : "",
                    paralysisBefore, a_actor.GetActorValue(paralysis),
                    animCleared ? ", frozen animation restored" : "");
            }
            return;
        }

        ++g_actorsRepaired;
        const bool has3D = a_actor.loadedData && a_actor.loadedData->data3D.get() != nullptr;
        const bool inScene = a_actor.GetCurrentScene() != nullptr;
        const char* resetNote = "";
        bool reset = false;
        if (!g_settings.resetRepairedActors) {
            resetNote = "; reset is turned off";
        } else if (!has3D) {
            resetNote = "; not loaded yet, no reset needed";
        } else if (inScene) {
            resetNote = "; in a scene, not reset";
        } else if (!MayReset(formID)) {
            resetNote = "; already reset moments ago, not reset again";
        } else {
            reset = true;
            resetNote = "; resetting (disable/enable)";
        }
        spdlog::info("Repaired stuck actor {} ({}{}): paralysis {} -> {}, animation speed {} -> {}{}.",
            Describe(a_actor), Name(a_origin), a_step ? ", re-check" : "",
            paralysisBefore, a_actor.GetActorValue(paralysis),
            animBefore, a_actor.GetActorValue(animMult),
            resetNote);

        if (reset) {
            // Same as the console fix: drops the limp ragdoll state.
            a_actor.Disable();
            a_actor.Enable(false);
        }
    }

    // ---- optional Resurrect hook --------------------------------------------

    // Actor::Resurrect(bool a_resetInventory, bool a_attach3D), vtable slot 0xCC
    // in CommonLibF4RD's Actor layout. The hook does nothing but call the game's
    // own function and then queue the normal check for that actor.
    constexpr std::size_t kResurrectSlot = 0xCC;
    using ResurrectFn = void (*)(RE::Actor*, bool, bool);
    ResurrectFn g_originalResurrect{ nullptr };
    std::atomic_bool g_hookAttempted{ false };

    void Resurrect_Hook(RE::Actor* a_this, bool a_resetInventory, bool a_attach3D)
    {
        g_originalResurrect(a_this, a_resetInventory, a_attach3D);
        if (a_this) {
            QueueCheck(a_this->GetFormID(), Origin::kResurrect, 0);
        }
    }

    [[nodiscard]] bool InSegment(std::uintptr_t a_address, REL::Segment::Name a_name)
    {
        const auto segment = REL::Module::get().segment(a_name);
        return a_address >= segment.address() && a_address < segment.address() + segment.size();
    }

    // Must run on the main thread with a live, non-player NPC.
    void TryInstallResurrectHook(RE::Actor& a_npc)
    {
        if (!g_settings.resurrectHook || g_hookAttempted.exchange(true)) {
            return;
        }

        const auto vtable = *reinterpret_cast<const std::uintptr_t*>(std::addressof(a_npc));
        auto* player = RE::PlayerCharacter::GetSingleton();
        const auto playerVtable = player ? *reinterpret_cast<const std::uintptr_t*>(player) : 0;
        const auto slotAddress = vtable + sizeof(void*) * kResurrectSlot;

        // Each check runs before anything is read from the address it vets.
        std::uintptr_t current = 0;
        const char* refusal = nullptr;
        if (!vtable || !InSegment(vtable, REL::Segment::rdata)) {
            refusal = "the NPC's function table is not in Fallout4.exe's read-only data";
        } else if (vtable == playerVtable) {
            refusal = "the function table belongs to the player";
        } else if (!InSegment(slotAddress, REL::Segment::rdata) ||
                   !InSegment(slotAddress + sizeof(void*) - 1, REL::Segment::rdata)) {
            refusal = "the Resurrect entry is outside the function table's segment";
        } else {
            current = *reinterpret_cast<const std::uintptr_t*>(slotAddress);
            if (!current || !InSegment(current, REL::Segment::text)) {
                refusal = "Actor::Resurrect does not point into Fallout4.exe's code (another mod may already hook it)";
            }
        }

        spdlog::info("Actor function table at {:#x} (module base {:#x}); Resurrect entry {:#x}.",
            vtable, REL::Module::get().base(), current);

        if (refusal) {
            spdlog::warn("Resurrect hook NOT installed: {}. The other checks still run.", refusal);
            return;
        }

        g_originalResurrect = reinterpret_cast<ResurrectFn>(current);
        REL::Relocation<std::uintptr_t> table{ vtable };
        table.write_vfunc(kResurrectSlot, reinterpret_cast<std::uintptr_t>(&Resurrect_Hook));
        g_hookInstalled = true;
        spdlog::info("Resurrect hook installed (slot {:#x}, original {:#x}).", kResurrectSlot, current);
    }

    // Engine events can arrive mid-load or on other threads; the work is done
    // on F4SE's main-thread task queue and the actor is looked up again by
    // form ID when it runs.
    void QueueCheck(std::uint32_t a_formID, Origin a_origin, std::uint8_t a_step)
    {
        const auto* tasks = F4SE::GetTaskInterface();
        if (!tasks || a_formID == 0) {
            return;
        }
        const auto generation = g_generation.load();
        tasks->AddTask([a_formID, a_origin, a_step, generation]() {
            if (generation != g_generation.load()) {
                return;  // a save was loaded since this was queued
            }
            try {
                auto* actor = RE::TESForm::GetFormByID<RE::Actor>(a_formID);
                if (!actor) {
                    return;
                }
                if (a_origin == Origin::kLoaded && !g_hookAttempted && g_settings.resurrectHook &&
                    actor->GetFormType() == RE::ENUM_FORM_ID::kACHR &&
                    static_cast<RE::TESObjectREFR*>(actor) != static_cast<RE::TESObjectREFR*>(RE::PlayerCharacter::GetSingleton())) {
                    TryInstallResurrectHook(*actor);
                }
                CheckActor(*actor, a_origin, a_step);
            } catch (const std::exception& e) {
                spdlog::error("Actor {:08X} failed safely: {}", a_formID, e.what());
            } catch (...) {
                spdlog::error("Actor {:08X} failed safely with an unknown exception.", a_formID);
            }
        });
    }

    class DeathSink final : public RE::BSTEventSink<RE::TESDeathEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent& a_event, RE::BSTEventSource<RE::TESDeathEvent>*) override
        {
            // dead == true is sent once the actor has finished dying.
            if (a_event.dead && a_event.actorDying) {
                QueueCheck(a_event.actorDying->GetFormID(), Origin::kDeath, 0);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    class LoadedSink final : public RE::BSTEventSink<RE::TESObjectLoadedEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent& a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
        {
            if (a_event.loaded) {
                QueueCheck(a_event.formID, Origin::kLoaded, 0);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    DeathSink g_deathSink;
    LoadedSink g_loadedSink;

    void OnGameDataReady()
    {
        static bool started = false;
        if (started) {
            return;
        }
        started = true;

        LoadSettings();

        auto* values = RE::ActorValue::GetSingleton();
        if (!values || !values->paralysis || !values->animationMult) {
            spdlog::critical("Paralysis/AnimationMult actor values are unavailable; StuckActorFix is inactive.");
            return;
        }

        bool deathReady = false;
        if (auto* source = RE::TESDeathEvent::GetEventSource()) {
            source->RegisterSink(&g_deathSink);
            deathReady = true;
        }
        bool loadedReady = false;
        if (auto* source = RE::TESObjectLoadedEvent::GetEventSource()) {
            source->RegisterSink(&g_loadedSink);
            loadedReady = true;
        }

        spdlog::info(
            "Ready. CleanCorpses={} RepairLivingActors={} FixAnimationMult={} ResetRepairedActors={} ResurrectHook={}. "
            "Death listener: {}; load listener: {}.{}",
            g_settings.cleanCorpses, g_settings.repairLiving, g_settings.fixAnimationMult,
            g_settings.resetRepairedActors, g_settings.resurrectHook,
            deathReady ? "on" : "UNAVAILABLE", loadedReady ? "on" : "UNAVAILABLE",
            g_settings.resurrectHook ? " The Resurrect hook installs when the first NPC loads." : "");
    }

    void F4SEAPI MessageHandler(F4SE::MessagingInterface::Message* a_message)
    {
        if (!a_message) {
            return;
        }
        switch (a_message->type) {
        case F4SE::MessagingInterface::kGameDataReady:
            OnGameDataReady();
            break;
        case F4SE::MessagingInterface::kPreLoadGame:
        case F4SE::MessagingInterface::kNewGame:
            ++g_generation;  // drop work queued for the previous game
            break;
        case F4SE::MessagingInterface::kPreSaveGame:
            {
                const auto corpses = g_corpsesCleaned.exchange(0);
                const auto living = g_actorsRepaired.exchange(0);
                if (corpses || living) {
                    spdlog::info("Since last save: cleaned {} corpses, repaired {} living actors{}.",
                        corpses, living, g_hookInstalled ? " (Resurrect hook installed)" : "");
                }
            }
            break;
        default:
            break;
        }
    }
}

extern "C" DLLEXPORT constinit F4SE::PluginVersionData F4SEPlugin_Version = MakeVersionData();

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Query(const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
    if (!a_f4se || !a_info || a_f4se->IsEditor()) {
        return false;
    }
    a_info->infoVersion = F4SE::PluginInfo::kVersion;
    a_info->name = kPluginName;
    a_info->version = 1;
    return true;
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* a_f4se)
{
    if (!a_f4se || a_f4se->IsEditor() || !InitializeLogger()) {
        return false;
    }
    F4SE::Init(a_f4se);

    const auto* messaging = F4SE::GetMessagingInterface();
    if (!messaging || !messaging->RegisterListener(MessageHandler)) {
        spdlog::critical("Could not register the F4SE messaging listener.");
        return false;
    }
    spdlog::info("Loaded. Waiting for game data.");
    return true;
}
