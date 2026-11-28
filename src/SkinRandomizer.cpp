// REW Universal Weapon Skin Randomizer 3.2.5
//
// Gives weapons on NPCs, in loot containers and placed in the world a random
// paint (a material-swap OMOD) that was made for that weapon.
//
// How a paint is matched to a weapon:
//  - the weapon has the paint's attach point, and
//  - the weapon carries every one of the paint's "Target OMOD Keywords".
// The game does not keep those target keywords in memory in a form this
// plugin can read, so they are read once at startup from the plugin files
// (the MNAM field of each OMOD record), using the file that wins the record.
//
// Rolls are deterministic: the same weapon instance always gets the same
// answer in a given save, so reloading never rerolls and nothing has to be
// remembered per weapon. Identical weapons in one inventory share a fixed set
// of rolls, and copies that already have a skin use those rolls up, so an
// inventory can be looked at any number of times.
//
// An inventory is looked at when its owner's cell attaches, when its 3D loads,
// when it is activated, when a weapon is added to it, and when its owner dies.
// An owner that has no inventory yet (a container nobody has looked into) is
// watched until the game builds it. A vendor's stock is looked at through the
// vendor.
//
// The plugin leaves your own things alone: your inventory, any actor or
// container you have put an item into, containers you built, and weapons
// lying in the world that were dropped (not placed by a plugin).
//
// No game code is hooked. All work runs on the main thread from F4SE's task
// queue, triggered by the engine's cell-attach, object-loaded, activate,
// container-changed, death and menu events, and by a timer for watched owners.

#include "SkinRandomizer.h"

#include <RE/Bethesda/Events.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <cstddef>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace
{
    // Fallout 4's OMOD property target for pwMaterialSwaps.
    constexpr std::uint32_t kMaterialSwapProperty = 0x59;
    constexpr std::string_view kLegendaryAttachPoint = "ap_Legendary";
    constexpr std::uint32_t kPlayerRefID = 0x14;

    using RuntimeFormID = std::uint32_t;

    // BGSObjectInstanceExtra::GetIndexData() reads the extra's mod list (the public member
    // `values`) without a null check. The engine can leave an ObjectInstance extra on an
    // inventory stack with that pointer null (a 3.2.0 crash in the inventory pass). Such an
    // extra simply has no mods, so every read of an extra's mods goes through this.
    [[nodiscard]] inline auto SafeIndexData(const RE::BGSObjectInstanceExtra* a_extra)
        -> decltype(a_extra->GetIndexData())
    {
        using Result = decltype(a_extra->GetIndexData());
        if (!a_extra) {
            return Result{};
        }
        if (!a_extra->values) {
            static std::atomic<bool> s_logged{ false };
            if (!s_logged.exchange(true)) {
                spdlog::warn("Found an object-instance extra with no mod list; treating it as having no mods "
                             "(this is logged once).");
            }
            return Result{};
        }
        return a_extra->GetIndexData();
    }

    // Same, for a held smart pointer to the extra, such as a biped object's modExtra.
    template <class T>
        requires(!std::is_pointer_v<T>)
    [[nodiscard]] inline auto SafeIndexData(const T& a_pointer)
        -> decltype(SafeIndexData(std::to_address(a_pointer)))
    {
        return SafeIndexData(std::to_address(a_pointer));
    }

    // ---- settings ---------------------------------------------------------

    std::uint32_t g_normalSkinChance{ 25 };
    std::uint32_t g_legendarySkinChance{ 80 };
    bool g_cosmeticOnly{ true };
    bool g_verboseLog{ false };
    bool g_allowUniversalSkins{ false };
    bool g_refreshHeldWeapons{ true };
    bool g_debugHeldWeapons{ false };
    bool g_skinStackedWeapons{ true };
    bool g_refreshWorldWeapons{ false };
    bool g_skinVendorStock{ true };
    bool g_checkCellsOnAttach{ true };
    bool g_skinSwappedWeapons{ true };

    // Paints, whole plugins and weapons the user does not want used ("plugin|FormID" pairs,
    // plugin file names).
    using FormSpecs = std::vector<std::pair<std::string, std::uint32_t>>;
    FormSpecs g_skipSkinSpecs;
    FormSpecs g_skipWeaponSpecs;
    std::vector<std::string> g_skipPlugins;

    // What made the plugin look at a reference. Counted for the summary in the log.
    enum class Trigger : std::size_t
    {
        kCellAttach,
        kLoaded,
        kActivated,
        kItemAdded,
        kDeath,
        kWatched,
        kVendor,
        kMenuClosed,
        kSaveLoaded,
        kContinued,
        kTotal
    };
    constexpr std::array<const char*, static_cast<std::size_t>(Trigger::kTotal)> kTriggerNames{
        "cell attached", "model loaded", "activated", "weapon added", "death", "watched (no inventory yet)",
        "vendor", "menu closed", "save loaded", "continued pile"
    };
    struct TriggerCount
    {
        std::atomic_uint32_t looks{ 0 };
        std::atomic_uint32_t skins{ 0 };
    };
    std::array<TriggerCount, static_cast<std::size_t>(Trigger::kTotal)> g_triggerCounts;
    // Weapons that were rolled (inventory weapons without a skin, with a paint made for them)
    // and how many of those the roll gave a skin. About NormalSkinChance percent expected.
    std::atomic_uint32_t g_weaponsRolled{ 0 };
    std::atomic_uint32_t g_weaponsWon{ 0 };
    Trigger g_currentTrigger{ Trigger::kLoaded };  // main thread only

    // Factions whose members are your companions: "plugin|FormID" pairs from the INI.
    // The default is CurrentCompanionFaction, which the game puts a recruited follower in.
    std::vector<std::pair<std::string, std::uint32_t>> g_companionFactionSpecs{ { "Fallout4.esm", 0x23C01 } };
    std::vector<const RE::TESFaction*> g_companionFactions;
    // A paint that fits more weapons than this was not made for one weapon.
    constexpr std::uint32_t kUniversalSkinWeapons = 4;

    // ---- state --------------------------------------------------------------

    // A skin OMOD and the attach point it occupies. Occupancy is decided by
    // comparing attach-point keywords, not by BGSMod::ObjectIndexData::index:
    // that byte is the engine's attach index (normally 0), not the position of
    // the attach point in the weapon's attach-parent list.
    struct SkinCandidate
    {
        RE::BGSMod::Attachment::Mod* mod{ nullptr };
        const RE::BGSKeyword* attachPoint{ nullptr };
    };

    using CandidateMap = std::unordered_map<RuntimeFormID, std::vector<SkinCandidate>>;

    // Built once at kGameDataReady, read-only afterwards.
    CandidateMap g_candidates;
    const RE::BGSKeyword* g_legendaryAttachPoint{ nullptr };
    std::unordered_set<RuntimeFormID> g_materialSwapOmods;
    // The OMODs this plugin hands out. They are left out of a weapon's identity,
    // so a weapon is the same weapon before and after it gets its skin.
    std::unordered_set<RuntimeFormID> g_skinOmods;

    std::atomic_bool g_initialized{ false };

    // Per-save seed for the deterministic rolls (stored in the co-save).
    std::atomic<std::uint64_t> g_seed{ 0 };

    // References the player has put an item into: never rolled. Stored in the
    // co-save.
    std::unordered_set<RuntimeFormID> g_playerTouched;
    std::mutex g_playerTouchedMutex;

    // While a save is loading, object-loaded events arrive before F4SE has
    // restored this plugin's co-save data (the seed). Hold them back until
    // kPostLoadGame.
    std::atomic_bool g_loadingSave{ false };
    std::vector<RuntimeFormID> g_deferredReferences;
    std::mutex g_deferredReferencesMutex;

    // Main thread only (task queue) ------------------------------------------
    // For each group of identical weapons in an inventory: how many copies it had,
    // and how many of them had a skin, when it was last decided. A group is decided
    // again when it has grown, or when it has the same size but fewer skins (the
    // weapons were replaced: a respawn or a vendor restock). A group that only
    // shrank is left alone, so taking the painted one of two identical weapons does
    // not paint the other. Kept for the session only; after a load everything is
    // decided again, with the same answers.
    struct DecidedGroup
    {
        std::uint32_t copies{ 0 };
        std::uint32_t skinned{ 0 };
    };
    std::unordered_map<std::uint64_t, DecidedGroup> g_decidedCopies;
    std::unordered_set<RuntimeFormID> g_loggedUnmatchedWeapons;
    std::unordered_set<RuntimeFormID> g_skinnedWorldReferences;  // this session, for the log
    std::unordered_map<RuntimeFormID, std::uint64_t> g_stableIDs;
    std::mutex g_mainStateMutex;  // only contended if the task queue is unavailable

    // References waiting to be looked at. Events only add to this list; one task
    // on the main thread works through it.
    std::vector<std::pair<RuntimeFormID, Trigger>> g_pendingReferences;
    std::unordered_set<RuntimeFormID> g_pendingSet;
    bool g_drainQueued{ false };
    // Inventories with stacked weapons that wait for a container menu to close.
    std::unordered_set<RuntimeFormID> g_waitingForMenuClose;
    // Owners that had no inventory when they were looked at (a container nobody has
    // looked into yet). A timer looks again until the game has built it. The number
    // counts the timer ticks since the inventory appeared.
    std::unordered_map<RuntimeFormID, std::uint32_t> g_watchedOwners;
    bool g_watchTaskQueued{ false };
    constexpr std::size_t kMaxWatchedOwners = 4096;
    std::mutex g_pendingMutex;

    // Containers that hold a vendor's stock. Selling to a vendor does not make them
    // "yours". Guarded by g_playerTouchedMutex.
    std::unordered_map<RuntimeFormID, const RE::TESFaction*> g_vendorChests;

    // ---- deterministic rolls ---------------------------------------------

    [[nodiscard]] constexpr std::uint64_t Mix(std::uint64_t a_value) noexcept
    {
        // splitmix64 finalizer
        a_value += 0x9E3779B97F4A7C15ull;
        a_value = (a_value ^ (a_value >> 30)) * 0xBF58476D1CE4E5B9ull;
        a_value = (a_value ^ (a_value >> 27)) * 0x94D049BB133111EBull;
        return a_value ^ (a_value >> 31);
    }

    [[nodiscard]] std::uint64_t NewSeed()
    {
        std::random_device device;
        const auto now = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        return Mix((static_cast<std::uint64_t>(device()) << 32) ^ device() ^ now) | 1ull;
    }

    // An ID for a form that does not change when the load order changes: the
    // name of the plugin that defines it plus its ID inside that plugin.
    // Forms created during play (FFxxxxxx) keep their runtime ID.
    [[nodiscard]] std::uint64_t StableID(const RE::TESForm* a_form)
    {
        if (!a_form) {
            return 0;
        }
        const auto formID = a_form->GetFormID();
        if ((formID >> 24) == 0xFF) {
            return formID;
        }
        const std::scoped_lock lock(g_mainStateMutex);
        if (const auto it = g_stableIDs.find(formID); it != g_stableIDs.end()) {
            return it->second;
        }
        std::uint64_t result = formID;
        if (const auto* file = a_form->GetFile(0)) {
            std::uint64_t hash = 1469598103934665603ull;  // FNV-1a of the lower-case file name
            for (const char c : file->GetFilename()) {
                hash ^= static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(c)));
                hash *= 1099511628211ull;
            }
            const std::uint32_t local = file->IsLight() ? (formID & 0xFFFu) : (formID & 0x00FFFFFFu);
            result = Mix(hash ^ local);
        }
        g_stableIDs.emplace(formID, result);
        return result;
    }

    // Identifies one weapon instance: who holds it (or which world reference
    // it is), which weapon it is, and which mods it has. Skins handed out by
    // this plugin are left out, so the key is the same before and after.
    [[nodiscard]] std::uint64_t InstanceKey(
        const RE::TESForm* a_owner,
        const RE::TESForm* a_weapon,
        const RE::ExtraDataList* a_extra,
        std::uint64_t a_salt = 0)
    {
        std::uint64_t key = Mix(g_seed.load() ^ 0x5245575F534B494Eull);
        key = Mix(key ^ StableID(a_owner));
        if (a_salt != 0) {
            // a vendor's restock day: new stock, new rolls
            key = Mix(key ^ a_salt ^ 0x56454E444F52ull);
        }
        key = Mix(key ^ StableID(a_weapon));

        std::vector<std::uint64_t> mods;
        if (const auto* instance = a_extra ? a_extra->GetByType<RE::BGSObjectInstanceExtra>() : nullptr) {
            for (const auto& entry : SafeIndexData(instance)) {
                if (g_skinOmods.contains(entry.objectID)) {
                    continue;
                }
                const auto* mod = RE::TESForm::GetFormByID(entry.objectID);
                mods.push_back(mod ? StableID(mod) : entry.objectID);
            }
        }
        std::ranges::sort(mods);
        for (const auto mod : mods) {
            key = Mix(key ^ mod);
        }
        return key;
    }

    [[nodiscard]] bool RollForSkin(std::uint64_t a_key, std::uint32_t a_chance) noexcept
    {
        return (Mix(a_key ^ 0x01) % 100) < a_chance;
    }

    [[nodiscard]] std::size_t PickIndex(std::uint64_t a_key, std::size_t a_count) noexcept
    {
        return a_count ? static_cast<std::size_t>(Mix(a_key ^ 0x02) % a_count) : 0;
    }

    // ---- co-save ---------------------------------------------------------

    // F4SE serialization identifiers are four-character codes. Keep the UID
    // stable across releases so existing saves continue to resolve this plugin.
    [[nodiscard]] constexpr std::uint32_t MakeFourCC(char a, char b, char c, char d) noexcept
    {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(a)) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 8) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 16) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(d)) << 24);
    }

    constexpr std::uint32_t kSerializationUniqueID = MakeFourCC('U', 'W', 'S', 'R');
    constexpr std::uint32_t kSeedRecord = MakeFourCC('S', 'E', 'E', 'D');
    constexpr std::uint32_t kTouchedRecord = MakeFourCC('P', 'T', 'C', 'H');
    // Versions 1.x stored 'WREF' (processed world references). It is no longer
    // needed and is skipped when found.
    constexpr std::uint32_t kRecordVersion = 1;
    constexpr std::uint32_t kMaxTouched = 1'000'000;

    [[nodiscard]] bool SkipRecordData(
        const F4SE::SerializationInterface* a_interface,
        std::uint32_t a_length)
    {
        std::array<std::byte, 1024> scratch{};
        std::uint32_t remaining = a_length;
        while (remaining > 0) {
            const auto chunk = static_cast<std::uint32_t>(
                std::min<std::size_t>(remaining, scratch.size()));
            const auto read = a_interface->ReadRecordData(scratch.data(), chunk);
            if (read != chunk) {
                spdlog::error("Could not skip an F4SE serialization record: read {} of {} bytes.", read, chunk);
                return false;
            }
            remaining -= read;
        }
        return true;
    }

    // One line per save: how often each trigger looked at something and how many skins
    // came of it, since the game started.
    void LogTriggerSummary()
    {
        static std::string s_last;
        std::string text;
        for (std::size_t i = 0; i < g_triggerCounts.size(); ++i) {
            const auto looks = g_triggerCounts[i].looks.load();
            if (looks == 0) {
                continue;
            }
            text += fmt::format("{}{}: {} looks, {} skins", text.empty() ? "" : "; ", kTriggerNames[i], looks,
                g_triggerCounts[i].skins.load());
        }
        const auto rolled = g_weaponsRolled.load();
        if (rolled > 0) {
            text += fmt::format("{}weapons rolled: {}, won: {} ({}%)", text.empty() ? "" : "; ", rolled,
                g_weaponsWon.load(), g_weaponsWon.load() * 100 / rolled);
        }
        if (text == s_last) {
            return;  // nothing new since the last save
        }
        s_last = text;
        spdlog::info("Summary since game start - {}.", text.empty() ? "nothing looked at yet" : text);
    }

    void F4SEAPI SaveState(const F4SE::SerializationInterface* a_interface)
    {
        if (!a_interface) {
            return;
        }
        try {
            const std::uint64_t seed = g_seed.load();
            if (!a_interface->WriteRecord(kSeedRecord, kRecordVersion, &seed, static_cast<std::uint32_t>(sizeof(seed)))) {
                spdlog::error("F4SE failed to write the roll seed.");
            }

            std::vector<std::uint32_t> payload;
            {
                const std::scoped_lock lock(g_playerTouchedMutex);
                payload.reserve(g_playerTouched.size() + 1);
                payload.push_back(0);
                payload.insert(payload.end(), g_playerTouched.begin(), g_playerTouched.end());
            }
            if (payload.size() - 1 > kMaxTouched) {
                payload.resize(kMaxTouched + 1);
            }
            payload[0] = static_cast<std::uint32_t>(payload.size() - 1);
            std::sort(payload.begin() + 1, payload.end());
            const auto bytes = static_cast<std::uint32_t>(payload.size() * sizeof(std::uint32_t));
            if (!a_interface->WriteRecord(kTouchedRecord, kRecordVersion, payload.data(), bytes)) {
                spdlog::error("F4SE failed to write the list of inventories you have used.");
            }
            LogTriggerSummary();
        } catch (const std::exception& e) {
            spdlog::error("Failed to save plugin data: {}", e.what());
        } catch (...) {
            spdlog::error("Failed to save plugin data due to an unknown exception.");
        }
    }

    void F4SEAPI LoadState(const F4SE::SerializationInterface* a_interface)
    {
        if (!a_interface) {
            return;
        }

        bool seedSeen = false;
        std::uint32_t restored = 0;
        std::uint32_t dropped = 0;
        std::unordered_set<RuntimeFormID> touched;

        try {
            std::uint32_t type = 0;
            std::uint32_t version = 0;
            std::uint32_t length = 0;
            while (a_interface->GetNextRecordInfo(type, version, length)) {
                if (type == kSeedRecord && version == kRecordVersion && length == sizeof(std::uint64_t)) {
                    std::uint64_t seed = 0;
                    if (a_interface->ReadRecordData(&seed, static_cast<std::uint32_t>(sizeof(seed))) != sizeof(seed)) {
                        spdlog::error("Could not read the roll seed from the save.");
                        break;
                    }
                    if (seed != 0) {
                        g_seed = seed;
                        seedSeen = true;
                    }
                } else if (type == kTouchedRecord && version == kRecordVersion && length >= sizeof(std::uint32_t)) {
                    std::uint32_t count = 0;
                    if (a_interface->ReadRecordData(&count, static_cast<std::uint32_t>(sizeof(count))) != sizeof(count)) {
                        break;
                    }
                    const auto expected = sizeof(std::uint32_t) +
                        static_cast<std::uint64_t>(count) * sizeof(std::uint32_t);
                    if (count > kMaxTouched || expected != length) {
                        spdlog::warn("Skipping a malformed record (count {}, length {}).", count, length);
                        if (!SkipRecordData(a_interface, length - static_cast<std::uint32_t>(sizeof(std::uint32_t)))) {
                            break;
                        }
                        continue;
                    }
                    std::vector<RuntimeFormID> saved(count);
                    const auto bytes = static_cast<std::uint32_t>(count * sizeof(RuntimeFormID));
                    if (bytes > 0 && a_interface->ReadRecordData(saved.data(), bytes) != bytes) {
                        spdlog::error("Could not read the list of inventories you have used.");
                        break;
                    }
                    for (const auto savedID : saved) {
                        // ResolveFormID follows plugins that moved in the load order.
                        std::optional<std::uint32_t> resolved;
                        if (savedID != 0) {
                            resolved = a_interface->ResolveFormID(savedID);
                        }
                        if (resolved && *resolved != 0) {
                            touched.insert(*resolved);
                            ++restored;
                        } else {
                            ++dropped;
                        }
                    }
                } else if (!SkipRecordData(a_interface, length)) {
                    break;
                }
            }
        } catch (const std::exception& e) {
            spdlog::error("Failed to load plugin data: {}", e.what());
        } catch (...) {
            spdlog::error("Failed to load plugin data due to an unknown exception.");
        }

        {
            const std::scoped_lock lock(g_playerTouchedMutex);
            g_playerTouched = std::move(touched);
        }
        if (!seedSeen) {
            g_seed = NewSeed();
        }
        spdlog::info(
            "Save data loaded: {} roll seed; {} inventories you have used ({} no longer exist).",
            seedSeen ? "existing" : "new", restored, dropped);
    }

    void F4SEAPI RevertState(const F4SE::SerializationInterface*)
    {
        g_seed = NewSeed();
        {
            const std::scoped_lock lock(g_mainStateMutex);
            g_decidedCopies.clear();
        }
        const std::scoped_lock lock(g_playerTouchedMutex);
        g_playerTouched.clear();
    }

    // ---- OMOD inspection -------------------------------------------------

    [[nodiscard]] bool IsMaterialSwapProperty(const RE::BGSMod::Property::Mod& a_property) noexcept
    {
        return a_property.target == kMaterialSwapProperty &&
               a_property.type == RE::BGSMod::Property::TYPE::kForm &&
               a_property.data.form &&
               a_property.data.form->GetFormType() == RE::ENUM_FORM_ID::kMSWP;
    }

    [[nodiscard]] bool HasMaterialSwapProperty(
        const RE::BGSMod::Attachment::Mod::Data& a_data,
        bool a_requireAdd)
    {
        if (!a_data.propertyMods || a_data.propertyModCount == 0) {
            return false;
        }

        for (std::uint32_t i = 0; i < a_data.propertyModCount; ++i) {
            const auto& property = a_data.propertyMods[i];
            if (IsMaterialSwapProperty(property) &&
                (!a_requireAdd || property.op == RE::BGSMod::Property::OP::kAdd)) {
                return true;
            }
        }
        return false;
    }

    // Weapon properties a paint may change besides its material swap without
    // changing how the weapon plays.
    constexpr std::uint32_t kValueProperty = 0x1D;
    constexpr std::uint32_t kKeywordsProperty = 0x1F;

    // Many paints (Gunmetal, Service Rifle stickers, the vanilla bat stains,
    // the Chinese grenade launcher paints) also raise the sale value a little
    // and add the "dn_HasMaterial..." keyword that the naming rules use to put
    // "Gold" or "Stained" in the weapon's name. Both are harmless.
    [[nodiscard]] bool IsHarmlessPaintProperty(const RE::BGSMod::Property::Mod& a_property)
    {
        if (a_property.target == kValueProperty) {
            return a_property.type == RE::BGSMod::Property::TYPE::kFloat;
        }
        if (a_property.target == kKeywordsProperty) {
            if (a_property.type != RE::BGSMod::Property::TYPE::kForm ||
                a_property.op != RE::BGSMod::Property::OP::kAdd ||
                !a_property.data.form ||
                a_property.data.form->GetFormType() != RE::ENUM_FORM_ID::kKYWD) {
                return false;
            }
            const auto* keyword = static_cast<const RE::BGSKeyword*>(a_property.data.form);
            const std::string_view id{ keyword->formEditorID.c_str() ? keyword->formEditorID.c_str() : "" };
            // Only naming keywords: never FeaturedItem, UnscrappableObject,
            // HasLegendary_..., animation or perk keywords.
            return id.find("dn_HasMaterial") != std::string_view::npos ||
                   id.find("dn_HasPaint") != std::string_view::npos;
        }
        return false;
    }

    // A cosmetic skin changes materials and nothing that affects play: every
    // property is a material swap (or a harmless value/name-keyword change, see
    // above) and it pulls in no other mods. Barrels, receivers, ammo and
    // similar parts that also swap a material are rejected.
    [[nodiscard]] bool IsPurelyCosmetic(const RE::BGSMod::Attachment::Mod::Data& a_data)
    {
        if (a_data.attachmentCount != 0) {
            return false;
        }
        bool swaps = false;
        for (std::uint32_t i = 0; i < a_data.propertyModCount; ++i) {
            const auto& property = a_data.propertyMods[i];
            if (IsMaterialSwapProperty(property)) {
                swaps = true;
            } else if (!IsHarmlessPaintProperty(property)) {
                return false;
            }
        }
        return swaps;
    }

    [[nodiscard]] const RE::BGSKeyword* GetAttachPointKeyword(const RE::BGSMod::Attachment::Mod& a_mod)
    {
        return RE::detail::BGSKeywordGetTypedKeywordByIndex(
            RE::KeywordType::kAttachPoint,
            a_mod.attachPoint.keywordIndex);
    }

    [[nodiscard]] std::string_view SourceFile(const RE::TESForm* a_form)
    {
        const auto* file = a_form ? a_form->GetFile(0) : nullptr;
        return file ? file->GetFilename() : "unknown file"sv;
    }

    [[nodiscard]] bool WeaponHasAttachPoint(
        const RE::BGSKeyword* a_wanted,
        const RE::TESObjectWEAP& a_weapon)
    {
        if (!a_wanted || !a_weapon.attachParents.array || a_weapon.attachParents.size == 0) {
            return false;
        }

        for (std::uint32_t i = 0; i < a_weapon.attachParents.size; ++i) {
            const auto* actual = RE::detail::BGSKeywordGetTypedKeywordByIndex(
                RE::KeywordType::kAttachPoint,
                a_weapon.attachParents.array[i].keywordIndex);
            if (actual == a_wanted) {
                return true;
            }
        }
        return false;
    }

    // Reads the weapon record's own keyword list (no engine call).
    [[nodiscard]] bool WeaponHasKeyword(const RE::TESObjectWEAP& a_weapon, const RE::BGSKeyword* a_keyword)
    {
        const auto& form = static_cast<const RE::BGSKeywordForm&>(a_weapon);
        if (!a_keyword || !form.keywords) {
            return false;
        }
        for (std::uint32_t i = 0; i < form.numKeywords; ++i) {
            if (form.keywords[i] == a_keyword) {
                return true;
            }
        }
        return false;
    }

    // ---- material folders ------------------------------------------------------
    // A paint that fits many weapons is only right for those whose materials it swaps. The
    // weapon's model folder (weapons\minigun) is compared with the folders of the materials
    // the paint swaps out.

    [[nodiscard]] std::string NormalizePath(std::string_view a_path, std::string_view a_stripPrefix)
    {
        std::string out;
        out.reserve(a_path.size());
        for (const char c : a_path) {
            out += c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (out.starts_with(a_stripPrefix)) {
            out.erase(0, a_stripPrefix.size());
        }
        return out;
    }

    // "weapons\minigun\minigun.nif" -> "weapons\minigun\" (the first two folders)
    [[nodiscard]] std::string ModelFolder(const RE::TESObjectWEAP& a_weapon)
    {
        const char* model = static_cast<const RE::TESModel&>(a_weapon).GetModel();
        if (!model || !*model) {
            return {};
        }
        const auto path = NormalizePath(model, "meshes\\");
        const auto first = path.find('\\');
        const auto second = first == std::string::npos ? first : path.find('\\', first + 1);
        return second == std::string::npos ? std::string{} : path.substr(0, second + 1);
    }

    // The material files the paint swaps out, from the material swap(s) it adds.
    [[nodiscard]] std::vector<std::string> SwappedMaterials(const RE::BGSMod::Attachment::Mod::Data& a_data)
    {
        std::vector<std::string> out;
        for (std::uint32_t i = 0; a_data.propertyMods && i < a_data.propertyModCount; ++i) {
            const auto& property = a_data.propertyMods[i];
            if (!IsMaterialSwapProperty(property) || property.op != RE::BGSMod::Property::OP::kAdd) {
                continue;
            }
            const auto* swap = property.data.form ? property.data.form->As<RE::BGSMaterialSwap>() : nullptr;
            if (!swap) {
                continue;
            }
            for (const auto& entry : swap->swapMap) {
                const char* source = entry.first.c_str();
                if (source && *source) {
                    out.push_back(NormalizePath(source, "materials\\"));
                }
            }
        }
        return out;
    }

    [[nodiscard]] bool SwapsMaterialsOf(const std::vector<std::string>& a_sources, const std::string& a_modelFolder)
    {
        return !a_modelFolder.empty() &&
               std::ranges::any_of(a_sources, [&](const std::string& a_source) { return a_source.starts_with(a_modelFolder); });
    }

    // ---- "Target OMOD Keywords" (MNAM) read from the plugin files -------------

    struct OmodTargets
    {
        std::vector<const RE::BGSKeyword*> keywords;
        bool unresolved{ false };  // a listed keyword does not exist in this game
    };

    using FileTargets = std::unordered_map<RuntimeFormID, OmodTargets>;
    std::unordered_map<const RE::TESFile*, FileTargets> g_targetsByFile;

    struct ReadStats
    {
        std::uint32_t files{ 0 };
        std::uint32_t unreadable{ 0 };
        std::uint32_t records{ 0 };
        std::uint32_t compressed{ 0 };
    };

#pragma pack(push, 1)
    // The 24-byte header of a record or group in a plugin file. For a group,
    // size is the whole group, flags holds the label and formID the group type.
    struct RawHeader
    {
        char type[4];
        std::uint32_t size;
        std::uint32_t flags;
        std::uint32_t formID;
        std::uint32_t stamp;
        std::uint16_t version;
        std::uint16_t unknown;
    };
#pragma pack(pop)
    static_assert(sizeof(RawHeader) == 24);

    constexpr std::uint32_t kCompressedRecord = 0x00040000;
    constexpr std::uint32_t kMaxHeaderData = 4u * 1024 * 1024;
    constexpr std::uint32_t kMaxRecordData = 4u * 1024 * 1024;

    [[nodiscard]] bool IsType(const char* a_type, const char* a_wanted) noexcept
    {
        return std::memcmp(a_type, a_wanted, 4) == 0;
    }

    // Calls a_func(type, data, size) for each field of a record.
    template <class F>
    void ForEachField(const std::vector<char>& a_data, F&& a_func)
    {
        std::size_t offset = 0;
        std::uint32_t longSize = 0;
        while (offset + 6 <= a_data.size()) {
            const char* type = a_data.data() + offset;
            std::uint16_t shortSize = 0;
            std::memcpy(&shortSize, a_data.data() + offset + 4, sizeof(shortSize));
            offset += 6;
            if (IsType(type, "XXXX") && shortSize == 4 && offset + 4 <= a_data.size()) {
                std::memcpy(&longSize, a_data.data() + offset, sizeof(longSize));
                offset += 4;
                continue;
            }
            const std::size_t size = longSize ? longSize : shortSize;
            longSize = 0;
            if (offset + size > a_data.size()) {
                break;
            }
            a_func(type, a_data.data() + offset, size);
            offset += size;
        }
    }

    // Turns an ID as written in a plugin file into the ID the form has now.
    [[nodiscard]] RuntimeFormID ToRuntimeID(
        std::uint32_t a_raw,
        const std::vector<const RE::TESFile*>& a_masters,
        const RE::TESFile* a_self)
    {
        const auto index = static_cast<std::size_t>(a_raw >> 24);
        const auto* owner = index < a_masters.size() ? a_masters[index] : a_self;
        if (!owner || owner->compileIndex == 0xFF) {
            return 0;
        }
        if (owner->IsLight()) {
            return 0xFE000000u | (static_cast<std::uint32_t>(owner->smallFileCompileIndex) << 12) | (a_raw & 0xFFFu);
        }
        return (static_cast<std::uint32_t>(owner->compileIndex) << 24) | (a_raw & 0x00FFFFFFu);
    }

    [[nodiscard]] bool ReadHeader(std::ifstream& a_input, std::uint64_t a_position, RawHeader& a_header)
    {
        a_input.clear();
        a_input.seekg(static_cast<std::streamoff>(a_position));
        return static_cast<bool>(a_input.read(reinterpret_cast<char*>(&a_header), sizeof(a_header)));
    }

    void ReadPluginTargets(RE::TESDataHandler& a_handler, const RE::TESFile& a_file, ReadStats& a_stats)
    {
        const auto path = std::filesystem::current_path() / "Data" / std::string(a_file.GetFilename());
        std::ifstream input(path, std::ios::binary);
        RawHeader header{};
        if (!input || !ReadHeader(input, 0, header) || !IsType(header.type, "TES4") || header.size > kMaxHeaderData) {
            ++a_stats.unreadable;
            return;
        }
        ++a_stats.files;

        std::vector<char> data(header.size);
        if (header.size && !input.read(data.data(), static_cast<std::streamsize>(header.size))) {
            ++a_stats.unreadable;
            return;
        }
        std::vector<const RE::TESFile*> masters;
        ForEachField(data, [&](const char* a_type, const char* a_field, std::size_t a_size) {
            if (IsType(a_type, "MAST")) {
                const std::string name(a_field, strnlen(a_field, a_size));
                masters.push_back(a_handler.LookupModByName(name));
            }
        });

        // Walk the top-level groups until the OMOD group.
        std::uint64_t position = sizeof(RawHeader) + static_cast<std::uint64_t>(header.size);
        std::uint64_t groupBegin = 0;
        std::uint64_t groupEnd = 0;
        while (ReadHeader(input, position, header)) {
            if (!IsType(header.type, "GRUP")) {
                position += sizeof(RawHeader) + static_cast<std::uint64_t>(header.size);
                continue;
            }
            if (header.size < sizeof(RawHeader)) {
                return;  // damaged file
            }
            if (header.formID == 0 && IsType(reinterpret_cast<const char*>(&header.flags), "OMOD")) {
                groupBegin = position + sizeof(RawHeader);
                groupEnd = position + header.size;
                break;
            }
            position += header.size;
        }
        if (groupEnd == 0) {
            return;  // this plugin has no OMOD records
        }

        auto& targets = g_targetsByFile[std::addressof(a_file)];
        position = groupBegin;
        while (position + sizeof(RawHeader) <= groupEnd && ReadHeader(input, position, header)) {
            if (IsType(header.type, "GRUP")) {
                if (header.size < sizeof(RawHeader)) {
                    return;
                }
                position += header.size;
                continue;
            }
            const auto next = position + sizeof(RawHeader) + static_cast<std::uint64_t>(header.size);
            if (IsType(header.type, "OMOD")) {
                ++a_stats.records;
                const auto formID = ToRuntimeID(header.formID, masters, std::addressof(a_file));
                if (header.flags & kCompressedRecord) {
                    ++a_stats.compressed;
                } else if (formID != 0 && header.size <= kMaxRecordData) {
                    data.assign(header.size, '\0');
                    if (header.size && !input.read(data.data(), static_cast<std::streamsize>(header.size))) {
                        return;
                    }
                    OmodTargets found;
                    ForEachField(data, [&](const char* a_type, const char* a_field, std::size_t a_size) {
                        if (!IsType(a_type, "MNAM")) {
                            return;
                        }
                        for (std::size_t i = 0; i + 4 <= a_size; i += 4) {
                            std::uint32_t raw = 0;
                            std::memcpy(&raw, a_field + i, sizeof(raw));
                            const auto keywordID = ToRuntimeID(raw, masters, std::addressof(a_file));
                            const auto* keyword = keywordID ? RE::TESForm::GetFormByID<RE::BGSKeyword>(keywordID) : nullptr;
                            if (keyword) {
                                found.keywords.push_back(keyword);
                            } else {
                                found.unresolved = true;
                            }
                        }
                    });
                    targets.insert_or_assign(formID, std::move(found));
                }
            }
            position = next;
        }
    }

    [[nodiscard]] const OmodTargets* FindTargets(const RE::BGSMod::Attachment::Mod& a_mod)
    {
        // The last file that contains the record is the one the game uses.
        const auto* file = a_mod.GetFile(-1);
        if (!file) {
            return nullptr;
        }
        const auto byFile = g_targetsByFile.find(file);
        if (byFile == g_targetsByFile.end()) {
            return nullptr;
        }
        const auto found = byFile->second.find(a_mod.GetFormID());
        return found == byFile->second.end() ? nullptr : std::addressof(found->second);
    }

    [[nodiscard]] std::string DescribeKeywords(const OmodTargets& a_targets)
    {
        std::string text;
        for (const auto* keyword : a_targets.keywords) {
            text += text.empty() ? "" : ", ";
            text += keyword->formEditorID.c_str();
        }
        if (a_targets.unresolved) {
            text += text.empty() ? "<missing keyword>" : ", <missing keyword>";
        }
        return text.empty() ? "none" : text;
    }

    // ---- settings file -----------------------------------------------------

    [[nodiscard]] std::uint32_t ParseChance(const std::string& a_value, std::uint32_t a_fallback)
    {
        try {
            // Signed parse: std::stoul("-5") wraps to a huge value and would
            // have been clamped to 100% instead of 0%.
            const auto parsed = std::stol(a_value);
            return static_cast<std::uint32_t>(std::clamp(parsed, 0L, 100L));
        } catch (...) {
            return a_fallback;
        }
    }

    [[nodiscard]] std::vector<std::string> SplitList(const std::string& a_value)
    {
        std::vector<std::string> items;
        std::size_t start = 0;
        while (start <= a_value.size()) {
            auto end = a_value.find(',', start);
            if (end == std::string::npos) {
                end = a_value.size();
            }
            auto item = a_value.substr(start, end - start);
            start = end + 1;
            const auto b = item.find_first_not_of(" \t");
            if (b == std::string::npos) {
                continue;
            }
            items.push_back(item.substr(b, item.find_last_not_of(" \t") - b + 1));
        }
        return items;
    }

    // "Plugin.esp|1A2B, Other.esl|800" -> pairs. Bad entries are reported and left out.
    [[nodiscard]] FormSpecs ParseFormSpecs(const std::string& a_value)
    {
        FormSpecs specs;
        for (const auto& item : SplitList(a_value)) {
            const auto bar = item.find('|');
            try {
                if (bar == std::string::npos || bar == 0) {
                    throw std::invalid_argument("no |");
                }
                auto file = item.substr(0, bar);
                file.erase(file.find_last_not_of(" \t") + 1);
                specs.emplace_back(file, static_cast<std::uint32_t>(std::stoul(item.substr(bar + 1), nullptr, 16)));
            } catch (...) {
                spdlog::warn("Ignoring bad list entry '{}' (expected PluginFile|FormID).", item);
            }
        }
        return specs;
    }

    [[nodiscard]] bool ParseBool(const std::string& a_value, bool a_fallback)
    {
        try {
            return std::stol(a_value) != 0;
        } catch (...) {
            return a_fallback;
        }
    }

    void LoadConfig()
    {
        g_normalSkinChance = 25;
        g_legendarySkinChance = 80;
        g_cosmeticOnly = true;
        g_verboseLog = false;
        const auto path = std::filesystem::current_path() /
            "Data" / "F4SE" / "Plugins" / "REW_UniversalWeaponSkinRandomizer.ini";

        try {
            std::filesystem::create_directories(path.parent_path());

            bool normalSeen = false;
            bool legendarySeen = false;
            bool cosmeticSeen = false;
            bool verboseSeen = false;
            bool universalSeen = false;
            bool companionSeen = false;
            bool refreshSeen = false;
            bool debugSeen = false;
            bool stackedSeen = false;
            bool worldRefreshSeen = false;
            bool vendorSeen = false;
            bool cellSeen = false;
            bool swappedSeen = false;
            bool skipSeen = false;
            std::ifstream input(path);
            std::string line;
            bool firstLine = true;
            while (input && std::getline(input, line)) {
                if (firstLine) {
                    firstLine = false;
                    if (line.size() >= 3 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) {
                        line.erase(0, 3);  // UTF-8 BOM from Notepad
                    }
                }
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                const auto first = line.find_first_not_of(" \t");
                if (first == std::string::npos || line[first] == ';' || line[first] == '#') {
                    continue;
                }
                const auto equals = line.find('=', first);
                if (equals == std::string::npos || equals <= first) {
                    continue;
                }
                const auto keyEnd = line.find_last_not_of(" \t", equals - 1);
                if (keyEnd == std::string::npos || keyEnd < first) {
                    continue;
                }
                const auto key = line.substr(first, keyEnd - first + 1);
                const auto valueStart = line.find_first_not_of(" \t", equals + 1);
                if (valueStart == std::string::npos) {
                    continue;
                }
                const auto valueEnd = line.find_first_of(";#", valueStart);
                const auto value = line.substr(valueStart, valueEnd == std::string::npos ? valueEnd : valueEnd - valueStart);

                if (key == "NormalSkinChance") {
                    normalSeen = true;
                    g_normalSkinChance = ParseChance(value, 25);
                } else if (key == "LegendarySkinChance") {
                    legendarySeen = true;
                    g_legendarySkinChance = ParseChance(value, 80);
                } else if (key == "CosmeticOnly") {
                    cosmeticSeen = true;
                    g_cosmeticOnly = ParseBool(value, true);
                } else if (key == "SkipSkins") {
                    skipSeen = true;
                    g_skipSkinSpecs = ParseFormSpecs(value);
                } else if (key == "SkipWeapons") {
                    skipSeen = true;
                    g_skipWeaponSpecs = ParseFormSpecs(value);
                } else if (key == "SkipPlugins") {
                    skipSeen = true;
                    g_skipPlugins.clear();
                    for (auto& name : SplitList(value)) {
                        std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        g_skipPlugins.push_back(std::move(name));
                    }
                } else if (key == "CompanionFactions") {
                    companionSeen = true;
                    std::vector<std::pair<std::string, std::uint32_t>> specs;
                    std::size_t start = 0;
                    while (start <= value.size()) {
                        auto end = value.find(',', start);
                        if (end == std::string::npos) {
                            end = value.size();
                        }
                        auto item = value.substr(start, end - start);
                        start = end + 1;
                        const auto bar = item.find('|');
                        if (bar == std::string::npos) {
                            continue;
                        }
                        auto trim = [](std::string a_text) {
                            const auto b = a_text.find_first_not_of(" \t");
                            if (b == std::string::npos) {
                                return std::string{};
                            }
                            return a_text.substr(b, a_text.find_last_not_of(" \t") - b + 1);
                        };
                        const auto file = trim(item.substr(0, bar));
                        try {
                            if (!file.empty()) {
                                specs.emplace_back(file, static_cast<std::uint32_t>(std::stoul(trim(item.substr(bar + 1)), nullptr, 16)));
                            }
                        } catch (...) {
                            spdlog::warn("Ignoring bad CompanionFactions entry '{}'.", item);
                        }
                    }
                    g_companionFactionSpecs = std::move(specs);  // empty list = no faction check
                } else if (key == "DebugHeldWeapons") {
                    debugSeen = true;
                    g_debugHeldWeapons = ParseBool(value, false);
                } else if (key == "RefreshHeldWeapons") {
                    refreshSeen = true;
                    g_refreshHeldWeapons = ParseBool(value, true);
                } else if (key == "SkinStackedWeapons") {
                    stackedSeen = true;
                    g_skinStackedWeapons = ParseBool(value, true);
                } else if (key == "SkinVendorStock") {
                    vendorSeen = true;
                    g_skinVendorStock = ParseBool(value, true);
                } else if (key == "CheckCellsOnAttach") {
                    cellSeen = true;
                    g_checkCellsOnAttach = ParseBool(value, true);
                } else if (key == "SkinWeaponsWithOwnSwap") {
                    swappedSeen = true;
                    g_skinSwappedWeapons = ParseBool(value, true);
                } else if (key == "RefreshWorldWeapons") {
                    worldRefreshSeen = true;
                    g_refreshWorldWeapons = ParseBool(value, false);
                } else if (key == "AllowUniversalSkins") {
                    universalSeen = true;
                    g_allowUniversalSkins = ParseBool(value, false);
                } else if (key == "VerboseLog") {
                    verboseSeen = true;
                    g_verboseLog = ParseBool(value, false);
                }
            }
            input.close();

            // Append any missing settings without discarding comments or other settings.
            if (!normalSeen || !legendarySeen || !cosmeticSeen || !verboseSeen || !universalSeen || !companionSeen || !refreshSeen || !debugSeen ||
                !stackedSeen || !worldRefreshSeen || !vendorSeen || !cellSeen || !swappedSeen || !skipSeen) {
                std::ofstream output(path, std::ios::app);
                if (!normalSeen) {
                    output << "\n; Chance (0-100) for an eligible, unskinned ordinary weapon to receive a skin.\n";
                    output << "NormalSkinChance=" << g_normalSkinChance << "\n";
                }
                if (!legendarySeen) {
                    output << "\n; Chance (0-100) for an eligible, unskinned legendary weapon to receive a skin.\n";
                    output << "LegendarySkinChance=" << g_legendarySkinChance << "\n";
                }
                if (!cosmeticSeen) {
                    output << "\n; 1 = only use OMODs that change nothing but the look: a material swap, plus at most the\n";
                    output << "; material name tag and small sale-value change many paints carry (recommended).\n";
                    output << "; 0 = also use OMODs that add a material swap alongside other properties or included mods.\n";
                    output << "CosmeticOnly=" << (g_cosmeticOnly ? 1 : 0) << "\n";
                }
                if (!debugSeen) {
                    output << "\n; 1 = log, for weapons an actor is holding when a skin is applied, whether the model the\n";
                    output << "; game built includes the skin (at once, then after 2, 6, 15 and 40 seconds).\n";
                    output << "DebugHeldWeapons=" << (g_debugHeldWeapons ? 1 : 0) << "\n";
                }
                if (!refreshSeen) {
                    output << "\n; 1 = when an actor is already holding a weapon that gets a skin, take the weapon off and\n";
                    output << "; put it back on so the skin shows in its hands. 0 = leave held weapons alone.\n";
                    output << "RefreshHeldWeapons=" << (g_refreshHeldWeapons ? 1 : 0) << "\n";
                }
                if (!stackedSeen) {
                    output << "\n; 1 = identical weapons that the game keeps as one stack (\"Pipe Pistol (2)\") can get skins\n";
                    output << "; too: one weapon at a time is taken from the stack. 0 = stacked weapons are left alone.\n";
                    output << "SkinStackedWeapons=" << (g_skinStackedWeapons ? 1 : 0) << "\n";
                }
                if (!skipSeen) {
                    output << "\n; Things never to use. Paints and weapons: PluginFile|FormID (hex), separated by commas.\n";
                    output << "; Plugins: file names separated by commas (none of that plugin's paints are used).\n";
                    output << "SkipSkins=\nSkipWeapons=\nSkipPlugins=\n";
                }
                if (!vendorSeen) {
                    output << "\n; 1 = a vendor's stock gets skins too. Selling to a vendor then no longer makes the stock\n";
                    output << "; \"yours\", so a weapon you sell can come back painted if you buy it again before the restock.\n";
                    output << "SkinVendorStock=" << (g_skinVendorStock ? 1 : 0) << "\n";
                }
                if (!cellSeen) {
                    output << "\n; 1 = look at the actors, containers and placed weapons of a cell as soon as the cell is\n";
                    output << "; attached, before their models are built. 0 = wait until each one's model has loaded.\n";
                    output << "CheckCellsOnAttach=" << (g_checkCellsOnAttach ? 1 : 0) << "\n";
                }
                if (!swappedSeen) {
                    output << "\n; 1 = weapons whose own record already swaps materials can get skins too.\n";
                    output << "SkinWeaponsWithOwnSwap=" << (g_skinSwappedWeapons ? 1 : 0) << "\n";
                }
                if (!worldRefreshSeen) {
                    output << "\n; 1 = after a weapon lying in the world gets a skin while its model is already shown, ask the\n";
                    output << "; game to rebuild the model. Test setting: only turn it on if such weapons do not show their skin.\n";
                    output << "RefreshWorldWeapons=" << (g_refreshWorldWeapons ? 1 : 0) << "\n";
                }
                if (!companionSeen) {
                    output << "\n; Actors in these factions are your companions and are never given skins.\n";
                    output << "; Format: PluginFile|FormID (hex), separated by commas. Empty = no faction check.\n";
                    output << "CompanionFactions=Fallout4.esm|23C01\n";
                }
                if (!universalSeen) {
                    output << "\n; 1 = also use paints that fit many different weapons (they usually only suit some of them).\n";
                    output << "AllowUniversalSkins=" << (g_allowUniversalSkins ? 1 : 0) << "\n";
                }
                if (!verboseSeen) {
                    output << "\n; 1 = also log every skin found at startup and every weapon that missed its roll.\n";
                    output << "VerboseLog=" << (g_verboseLog ? 1 : 0) << "\n";
                }
            }
        } catch (const std::exception& e) {
            spdlog::warn("Could not read skin randomizer INI (using defaults): {}", e.what());
            g_normalSkinChance = 25;
            g_legendarySkinChance = 80;
            g_cosmeticOnly = true;
            g_verboseLog = false;
        }
    }

    // ---- discovery -----------------------------------------------------------

    void DiscoverSkins()
    {
        g_candidates.clear();
        g_legendaryAttachPoint = nullptr;
        g_materialSwapOmods.clear();
        g_skinOmods.clear();
        g_targetsByFile.clear();

        auto* handler = RE::TESDataHandler::GetSingleton();
        if (!handler) {
            spdlog::error("TESDataHandler is unavailable; skin randomization disabled.");
            return;
        }

        const auto& weapons = handler->GetFormArray<RE::TESObjectWEAP>();
        const auto& omods = handler->GetFormArray<RE::BGSMod::Attachment::Mod>();
        const auto& keywords = handler->GetFormArray<RE::BGSKeyword>();

        for (auto* keyword : keywords) {
            if (keyword && keyword->formEditorID == kLegendaryAttachPoint) {
                g_legendaryAttachPoint = keyword;
                break;
            }
        }
        if (!g_legendaryAttachPoint) {
            spdlog::warn("Keyword {} was not found; every weapon will use NormalSkinChance.", kLegendaryAttachPoint);
        }

        // Read each loaded plugin's OMOD records for their target keywords.
        ReadStats stats;
        for (auto* file : handler->files) {
            if (!file || file->compileIndex == 0xFF) {
                continue;  // not loaded
            }
            try {
                ReadPluginTargets(*handler, *file, stats);
            } catch (const std::exception& e) {
                ++stats.unreadable;
                spdlog::warn("Could not read {}: {}", file->GetFilename(), e.what());
            }
        }
        spdlog::info(
            "Read {} OMOD records from {} plugin files ({} files unreadable, {} compressed records skipped).",
            stats.records, stats.files, stats.unreadable, stats.compressed);

        // Every keyword that at least one weapon carries, to explain paints
        // that fit nothing.
        std::unordered_set<const RE::BGSKeyword*> weaponKeywords;
        for (auto* weapon : weapons) {
            if (!weapon) {
                continue;
            }
            const auto& form = static_cast<const RE::BGSKeywordForm&>(*weapon);
            for (std::uint32_t i = 0; form.keywords && i < form.numKeywords; ++i) {
                weaponKeywords.insert(form.keywords[i]);
            }
        }
        std::map<std::string, std::uint32_t> keywordsNoWeaponHas;

        std::uint32_t rejectedNonCosmetic = 0;
        std::uint32_t rejectedNoAttachPoint = 0;
        std::uint32_t rejectedNoTargets = 0;
        std::uint32_t rejectedUniversal = 0;
        std::uint32_t matchedNothing = 0;
        std::uint32_t oddLinesLeft = 40;

        struct SourceTotals
        {
            std::uint32_t skins{ 0 };
            std::size_t pairs{ 0 };
        };
        std::map<std::string, SourceTotals> bySource;

        for (auto* omod : omods) {
            if (!omod) {
                continue;
            }

            RE::BGSMod::Attachment::Mod::Data data{};
            omod->GetData(data);

            if (!HasMaterialSwapProperty(data, false)) {
                continue;
            }
            g_materialSwapOmods.insert(omod->GetFormID());

            // Only weapon-targeting OMODs that ADD a material swap are candidates.
            if (!HasMaterialSwapProperty(data, true)) {
                continue;
            }
            if (!data.targetFormType.any(RE::ENUM_FORM_ID::kWEAP) &&
                !omod->targetFormType.any(RE::ENUM_FORM_ID::kWEAP)) {
                continue;
            }
            if (g_cosmeticOnly && !IsPurelyCosmetic(data)) {
                ++rejectedNonCosmetic;
                continue;
            }

            const auto* attachPoint = GetAttachPointKeyword(*omod);
            if (!attachPoint) {
                ++rejectedNoAttachPoint;
                continue;
            }
            // Never use the legendary slot as a skin slot.
            if (attachPoint == g_legendaryAttachPoint) {
                continue;
            }

            // Without known target keywords there is no way to tell which weapon
            // a paint was made for, so it is not used.
            const auto* targets = FindTargets(*omod);
            if (!targets || targets->unresolved || targets->keywords.empty()) {
                ++rejectedNoTargets;
                if (g_verboseLog) {
                    spdlog::info("Not used: skin OMOD {:08X} [{}]: target keywords {}.",
                        omod->GetFormID(), SourceFile(omod),
                        targets ? DescribeKeywords(*targets) : std::string("could not be read"));
                }
                continue;
            }

            std::uint32_t matchedWeapons = 0;
            std::vector<RE::TESObjectWEAP*> fits;
            for (auto* weapon : weapons) {
                if (!weapon || !WeaponHasAttachPoint(attachPoint, *weapon)) {
                    continue;
                }
                const bool hasAll = std::ranges::all_of(targets->keywords, [weapon](const RE::BGSKeyword* a_keyword) {
                    return WeaponHasKeyword(*weapon, a_keyword);
                });
                if (!hasAll) {
                    continue;
                }
                ++matchedWeapons;
                fits.push_back(weapon);
            }
            if (matchedWeapons > kUniversalSkinWeapons && !g_allowUniversalSkins) {
                // Fits many weapons by keyword: keep only those whose materials it really swaps.
                const auto sources = SwappedMaterials(data);
                std::erase_if(fits, [&](RE::TESObjectWEAP* a_weapon) {
                    return !SwapsMaterialsOf(sources, ModelFolder(*a_weapon));
                });
                if (fits.empty()) {
                    ++rejectedUniversal;
                    spdlog::info("Not used: skin OMOD {:08X} [{}] needs only [{}] and fits {} weapons, but swaps no material of any of them (AllowUniversalSkins=0).",
                        omod->GetFormID(), SourceFile(omod), DescribeKeywords(*targets), matchedWeapons);
                    continue;
                }
                std::string folders;
                std::unordered_set<std::string> seen;
                for (auto* weapon : fits) {
                    if (const auto folder = ModelFolder(*weapon); seen.insert(folder).second) {
                        folders += (folders.empty() ? "" : ", ") + folder;
                    }
                }
                spdlog::info("Wide skin OMOD {:08X} [{}] fits {} weapons by keyword; kept {} whose materials it swaps ({}).",
                    omod->GetFormID(), SourceFile(omod), matchedWeapons, fits.size(), folders);
                matchedWeapons = static_cast<std::uint32_t>(fits.size());
            }
            for (auto* weapon : fits) {
                g_candidates[weapon->GetFormID()].push_back({ omod, attachPoint });
            }

            if (matchedWeapons == 0) {
                ++matchedNothing;
                for (const auto* keyword : targets->keywords) {
                    if (!weaponKeywords.contains(keyword)) {
                        ++keywordsNoWeaponHas[keyword->formEditorID.c_str()];
                    }
                }
            } else {
                auto& totals = bySource[std::string(SourceFile(omod))];
                ++totals.skins;
                totals.pairs += matchedWeapons;
            }

            // A paint normally fits one weapon (or a few variants). Show the
            // unusual ones so wrong matches are easy to spot.
            const bool odd = matchedWeapons == 0 || matchedWeapons > 4;
            if (g_verboseLog || (odd && oddLinesLeft > 0)) {
                if (odd && !g_verboseLog) {
                    --oddLinesLeft;
                }
                spdlog::info("Skin OMOD {:08X} [{}] at {}: needs [{}]; fits {} weapon(s).",
                    omod->GetFormID(), SourceFile(omod), attachPoint->formEditorID.c_str(),
                    DescribeKeywords(*targets), matchedWeapons);
            }
        }

        std::size_t totalPairs = 0;
        std::uint32_t totalSkins = 0;
        for (const auto& [source, totals] : bySource) {
            totalPairs += totals.pairs;
            totalSkins += totals.skins;
            spdlog::info("Skin source {}: {} skins, {} weapon/skin pairs.", source, totals.skins, totals.pairs);
        }
        spdlog::info(
            "Found {} usable skins for {} weapons ({} weapon/skin pairs). Not used: {} that fit no loaded weapon, "
            "{} wide paints that swap no material of the weapons they fit, {} without readable target keywords, {} non-cosmetic (CosmeticOnly={}), {} without an attach point.",
            totalSkins, g_candidates.size(), totalPairs, matchedNothing,
            rejectedUniversal, rejectedNoTargets, rejectedNonCosmetic, g_cosmeticOnly ? 1 : 0, rejectedNoAttachPoint);

        for (const auto& [keyword, count] : keywordsNoWeaponHas) {
            spdlog::info("{} skin(s) need keyword {}, which no loaded weapon carries.", count, keyword);
        }

        for (const auto& entry : g_candidates) {
            for (const auto& skin : entry.second) {
                if (skin.mod) {
                    g_skinOmods.insert(skin.mod->GetFormID());
                }
            }
        }

        // The user's skip lists. Skipped paints stay in g_skinOmods, so a weapon that
        // already carries one keeps its identity.
        if (!g_skipSkinSpecs.empty() || !g_skipWeaponSpecs.empty() || !g_skipPlugins.empty()) {
            std::unordered_set<RuntimeFormID> skipSkins;
            std::unordered_set<RuntimeFormID> skipWeapons;
            for (const auto& [file, id] : g_skipSkinSpecs) {
                if (const auto* form = handler->LookupForm(id, file)) {
                    skipSkins.insert(form->GetFormID());
                } else {
                    spdlog::warn("SkipSkins: {}|{:X} is not in this load order.", file, id);
                }
            }
            for (const auto& [file, id] : g_skipWeaponSpecs) {
                if (const auto* form = handler->LookupForm(id, file)) {
                    skipWeapons.insert(form->GetFormID());
                } else {
                    spdlog::warn("SkipWeapons: {}|{:X} is not in this load order.", file, id);
                }
            }
            std::size_t removedPairs = 0;
            std::size_t removedWeapons = 0;
            for (auto it = g_candidates.begin(); it != g_candidates.end();) {
                if (skipWeapons.contains(it->first)) {
                    removedPairs += it->second.size();
                    ++removedWeapons;
                    it = g_candidates.erase(it);
                    continue;
                }
                const auto before = it->second.size();
                std::erase_if(it->second, [&](const SkinCandidate& a_skin) {
                    if (!a_skin.mod || skipSkins.contains(a_skin.mod->GetFormID())) {
                        return true;
                    }
                    std::string source{ SourceFile(a_skin.mod) };
                    std::ranges::transform(source, source.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    return std::ranges::find(g_skipPlugins, source) != g_skipPlugins.end();
                });
                removedPairs += before - it->second.size();
                it = it->second.empty() ? g_candidates.erase(it) : std::next(it);
            }
            spdlog::info("Skip lists: left out {} weapon/skin pairs ({} weapons skipped by name); {} weapons can still get skins.",
                removedPairs, removedWeapons, g_candidates.size());
        }

        std::uint32_t swappedWeapons = 0;
        for (const auto& entry : g_candidates) {
            const auto* weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(entry.first);
            if (weapon && weapon->swapForm) {
                ++swappedWeapons;
            }
        }
        if (swappedWeapons > 0) {
            spdlog::info("{} of those weapons already swap materials in their own record: they {} (SkinWeaponsWithOwnSwap={}).",
                swappedWeapons, g_skinSwappedWeapons ? "can get skins" : "are left alone", g_skinSwappedWeapons ? 1 : 0);
        }

        g_targetsByFile.clear();  // only needed during discovery
    }

    // ---- what a weapon instance already has ------------------------------------

    struct AttachedMods
    {
        bool hasSkin{ false };
        RuntimeFormID skinMod{ 0 };  // the skin OMOD, if the skin is one
        bool legendary{ false };
        std::vector<const RE::BGSKeyword*> occupiedAttachPoints;
        // Enabled mods that are neither a skin nor the legendary effect: the
        // weapon's barrel, grip, receiver... 0 means the game has not applied
        // the weapon's default template yet.
        std::size_t parts{ 0 };
    };

    // Counts weapons left alone because their parts were not built yet; logged once.
    std::atomic<std::uint64_t> g_partlessSkips{ 0 };

    // Weapons seen without parts, by holder and weapon: logged when seen (first 60), and
    // again once when one of them is later found with its parts built.
    std::mutex g_partlessMutex;
    std::unordered_set<std::uint64_t> g_partlessSeen;

    [[nodiscard]] std::uint64_t PartlessKey(const RE::TESForm* a_owner, const RE::TESObjectWEAP* a_weapon)
    {
        return (static_cast<std::uint64_t>(a_owner ? a_owner->GetFormID() : 0) << 32) |
               (a_weapon ? a_weapon->GetFormID() : 0);
    }

    void NotePartlessSkip(
        const RE::TESForm* a_owner,
        const RE::TESObjectWEAP* a_weapon,
        const RE::ExtraDataList* a_extra,
        std::string_view a_where)
    {
        const auto n = g_partlessSkips.fetch_add(1);
        {
            const std::scoped_lock lock(g_partlessMutex);
            if (!g_partlessSeen.insert(PartlessKey(a_owner, a_weapon)).second) {
                return;   // this holder and weapon were logged already
            }
        }
        if (n >= 60) {
            return;
        }
        // What the weapon's mod list looks like: missing (normal before the default
        // template is applied) or present but holding no parts (already broken).
        std::string state = "no mod list yet";
        if (const auto* instance = a_extra ? a_extra->GetByType<RE::BGSObjectInstanceExtra>() : nullptr) {
            std::size_t total = 0;
            std::size_t enabled = 0;
            for (const auto& entry : SafeIndexData(instance)) {
                ++total;
                if (entry.disabled == 0) {
                    ++enabled;
                }
            }
            state = fmt::format("mod list present with {} entr{} ({} enabled) but no parts", total,
                total == 1 ? "y" : "ies", enabled);
        }
        const auto* reference = a_owner ? a_owner->As<RE::TESObjectREFR>() : nullptr;
        const auto* base = reference ? reference->GetObjectReference() : nullptr;
        const auto* cell = reference ? reference->parentCell : nullptr;
        spdlog::info(
            "Weapon without parts: {:08X} [{}] in {} {:08X} (base {:08X} [{}], cell {:08X} [{}]); {}; left unskinned.",
            a_weapon ? a_weapon->GetFormID() : 0, a_weapon ? SourceFile(a_weapon) : "?", a_where,
            a_owner ? a_owner->GetFormID() : 0, base ? base->GetFormID() : 0, base ? SourceFile(base) : "-",
            cell ? cell->GetFormID() : 0, cell ? SourceFile(cell) : "-", state);
    }

    void NotePartsBuilt(const RE::TESForm* a_owner, const RE::TESObjectWEAP* a_weapon)
    {
        {
            const std::scoped_lock lock(g_partlessMutex);
            if (g_partlessSeen.empty() || g_partlessSeen.erase(PartlessKey(a_owner, a_weapon)) == 0) {
                return;
            }
        }
        spdlog::info("Weapon {:08X} in {:08X}, seen earlier without parts, now has its parts.",
            a_weapon ? a_weapon->GetFormID() : 0, a_owner ? a_owner->GetFormID() : 0);
    }

    [[nodiscard]] AttachedMods InspectAttachedMods(const RE::ExtraDataList* a_extra)
    {
        AttachedMods result;
        if (!a_extra) {
            return result;
        }

        // The engine's explicit ExtraMaterialSwap is authoritative: do not touch it.
        if (a_extra->HasType(RE::EXTRA_DATA_TYPE::kMaterialSwap)) {
            result.hasSkin = true;
        }

        const auto* objectInstance = a_extra->GetByType<RE::BGSObjectInstanceExtra>();
        if (!objectInstance) {
            return result;
        }

        for (const auto& entry : SafeIndexData(objectInstance)) {
            if (g_materialSwapOmods.contains(entry.objectID)) {
                result.hasSkin = true;
                if (result.skinMod == 0 || entry.disabled == 0) {
                    result.skinMod = entry.objectID;
                }
            }
            if (entry.disabled != 0) {
                continue;
            }
            const auto* mod = RE::TESForm::GetFormByID<RE::BGSMod::Attachment::Mod>(entry.objectID);
            if (!mod) {
                continue;
            }
            const auto* attachPoint = GetAttachPointKeyword(*mod);
            if (!attachPoint) {
                continue;
            }
            if (g_legendaryAttachPoint && attachPoint == g_legendaryAttachPoint) {
                result.legendary = true;
            } else if (!g_materialSwapOmods.contains(entry.objectID)) {
                ++result.parts;
            }
            result.occupiedAttachPoints.push_back(attachPoint);
        }
        return result;
    }

    [[nodiscard]] const std::vector<SkinCandidate>* FindCandidates(const RE::TESObjectWEAP* a_weapon)
    {
        if (!a_weapon || (a_weapon->swapForm && !g_skinSwappedWeapons)) {
            return nullptr;
        }
        const auto found = g_candidates.find(a_weapon->GetFormID());
        return found == g_candidates.end() || found->second.empty() ? nullptr : &found->second;
    }

    [[nodiscard]] std::vector<const SkinCandidate*> BuildEligibleCandidates(
        const std::vector<SkinCandidate>& a_candidates,
        const AttachedMods& a_attached)
    {
        std::vector<const SkinCandidate*> eligible;
        eligible.reserve(a_candidates.size());
        for (const auto& candidate : a_candidates) {
            if (!candidate.mod || !candidate.attachPoint) {
                continue;
            }
            const bool occupied = std::ranges::find(a_attached.occupiedAttachPoints, candidate.attachPoint) !=
                                  a_attached.occupiedAttachPoints.end();
            if (!occupied) {
                eligible.push_back(&candidate);
            }
        }
        return eligible;
    }

    // Decides whether a weapon lying in the world gets a skin and which one.
    // Returns nullptr for "no skin".
    [[nodiscard]] const SkinCandidate* ChooseSkin(
        const RE::TESForm* a_owner,
        const RE::TESObjectWEAP* a_weapon,
        const RE::ExtraDataList* a_extra,
        const std::vector<SkinCandidate>& a_candidates,
        bool& a_legendary)
    {
        const auto attached = InspectAttachedMods(a_extra);
        a_legendary = attached.legendary;
        if (attached.hasSkin) {
            return nullptr;
        }
        if (attached.parts == 0) {
            // No parts yet: the game builds them from the weapon's default template
            // when it first needs the instance. Attaching a skin now would create a
            // mod list holding only the skin, the template would never be applied,
            // and the weapon would have no barrel, grip or receiver. A later trigger
            // (model loaded, activated, added) looks again.
            NotePartlessSkip(a_owner, a_weapon, a_extra, "the world, reference");
            return nullptr;
        }
        NotePartsBuilt(a_owner, a_weapon);
        const auto eligible = BuildEligibleCandidates(a_candidates, attached);
        if (eligible.empty()) {
            return nullptr;
        }
        const auto key = InstanceKey(a_owner, a_weapon, a_extra);
        const auto chance = attached.legendary ? g_legendarySkinChance : g_normalSkinChance;
        if (!RollForSkin(key, chance)) {
            return nullptr;
        }
        return eligible[PickIndex(key, eligible.size())];
    }

    [[nodiscard]] bool IsPlayerTouched(RuntimeFormID a_referenceID)
    {
        const std::scoped_lock lock(g_playerTouchedMutex);
        return g_playerTouched.contains(a_referenceID);
    }

    [[nodiscard]] bool IsVendorChest(RuntimeFormID a_referenceID)
    {
        const std::scoped_lock lock(g_playerTouchedMutex);
        return g_vendorChests.contains(a_referenceID);
    }

    // The day the vendor last restocked (0 if this is no vendor container). Part of
    // the roll, so every restock is rolled afresh.
    [[nodiscard]] std::uint64_t VendorRestockDay(RuntimeFormID a_referenceID)
    {
        const std::scoped_lock lock(g_playerTouchedMutex);
        const auto it = g_vendorChests.find(a_referenceID);
        return it != g_vendorChests.end() && it->second ? it->second->vendorData.lastDayReset : 0;
    }

    [[nodiscard]] RE::BGSInventoryItem::Stack* FindStack(RE::BGSInventoryItem& a_item, std::uint32_t a_stackID)
    {
        auto* stack = a_item.stackData.get();
        for (std::uint32_t i = 0; stack && i < a_stackID; ++i) {
            stack = stack->nextStack.get();
        }
        return stack;
    }

    // ---- companions ----------------------------------------------------------

    void ResolveCompanionFactions()
    {
        g_companionFactions.clear();
        auto* handler = RE::TESDataHandler::GetSingleton();
        for (const auto& [file, id] : g_companionFactionSpecs) {
            const auto* form = handler ? handler->LookupForm<RE::TESFaction>(id, file) : nullptr;
            if (form) {
                g_companionFactions.push_back(form);
                spdlog::info("Companion faction {}|{:X} found: '{}'.", file, id, RE::TESFullName::GetFullName(*form));
            } else {
                spdlog::warn("Companion faction {}|{:X} is not a faction in this load order: it is not used.", file, id);
            }
        }
        if (g_companionFactions.empty()) {
            spdlog::warn("No companion faction is known, so companions can receive skins until you trade with them.");
        }
    }

    [[nodiscard]] bool IsCompanion(RE::Actor& a_actor)
    {
        for (const auto* faction : g_companionFactions) {
            if (a_actor.IsInFaction(faction)) {
                return true;
            }
        }
        return false;
    }

    template <class F>
    void RunGuarded(const char* a_what, F&& a_func);
    void QueueReference(RuntimeFormID a_formID, Trigger a_trigger);

    // ---- making a held weapon show its skin ---------------------------------------
    // A weapon an actor already holds keeps the model it was built with. Taking it off and
    // putting it back on makes the game rebuild the model from the weapon's current mods.

    struct HeldWeapon
    {
        RE::TESBoundObject* object{ nullptr };
        RE::TBO_InstanceData* instanceData{ nullptr };
        std::uint32_t stackID{ 0 };
    };

    // A stack of the weapon that carries the given mod (held only if a_heldOnly); false if none.
    [[nodiscard]] bool FindWeaponStack(
        RE::BGSInventoryList& a_list,
        RuntimeFormID a_weaponID,
        RuntimeFormID a_modID,
        bool a_heldOnly,
        HeldWeapon& a_out)
    {
        RE::BSAutoReadLock lock{ a_list.rwLock };
        for (auto& item : a_list.data) {
            if (!item.object || item.object->GetFormID() != a_weaponID) {
                continue;
            }
            std::uint32_t id = 0;
            for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++id) {
                if (stack->count != 1 || (a_heldOnly && !stack->IsEquipped())) {
                    continue;
                }
                const auto* extra = stack->extra.get();
                const auto* mods = extra ? extra->GetByType<RE::BGSObjectInstanceExtra>() : nullptr;
                if (!mods) {
                    continue;
                }
                for (const auto& entry : SafeIndexData(mods)) {
                    if (entry.objectID == a_modID && entry.disabled == 0) {
                        a_out = { item.object, item.GetInstanceData(id), id };
                        return true;
                    }
                }
            }
        }
        return false;
    }

    void RefreshHeldWeapon(RuntimeFormID a_actorID, RuntimeFormID a_weaponID, RuntimeFormID a_modID)
    {
        auto* actor = RE::TESForm::GetFormByID<RE::Actor>(a_actorID);
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!actor || actor->IsDeleted() || actor->IsDead(false) || a_actorID == kPlayerRefID ||
            static_cast<RE::TESObjectREFR*>(actor) == static_cast<RE::TESObjectREFR*>(player)) {
            return;
        }
        // Leave actors alone while they are busy: no 3D yet means the model has not been built
        // (it will be built with the skin), and combat or a scene should not be interrupted.
        if (!actor->loadedData || !actor->loadedData->data3D.get() || actor->IsInCombat() ||
            actor->GetCurrentScene() != nullptr || !actor->inventoryList) {
            if (g_verboseLog) {
                spdlog::info("Held weapon of {:08X} not refreshed (no 3D yet, in combat, or in a scene).", a_actorID);
            }
            return;
        }
        auto* manager = RE::ActorEquipManager::GetSingleton();
        HeldWeapon held;
        if (!manager || !FindWeaponStack(*actor->inventoryList, a_weaponID, a_modID, true, held)) {
            return;  // no longer held, or no longer skinned
        }

        {
            const RE::BGSObjectInstance instance(held.object, held.instanceData);
            manager->UnequipObject(actor, std::addressof(instance), 1, nullptr, held.stackID, false, false, false, true, nullptr);
        }
        // The stack can move after taking the weapon off: find it again, then hand it back.
        HeldWeapon back;
        const bool found = FindWeaponStack(*actor->inventoryList, a_weaponID, a_modID, false, back);
        if (!found) {
            back = held;
        }
        const RE::BGSObjectInstance instance(back.object, back.instanceData);
        manager->EquipObject(actor, instance, back.stackID, 1, nullptr, false, false, false, true, false);

        HeldWeapon check;
        if (!FindWeaponStack(*actor->inventoryList, a_weaponID, a_modID, true, check)) {
            // never leave an actor unarmed because of this
            manager->EquipObject(actor, instance, back.stackID, 1, nullptr, false, true, false, true, false);
            if (!FindWeaponStack(*actor->inventoryList, a_weaponID, a_modID, true, check)) {
                spdlog::warn("Could not put weapon {:08X} back in the hands of actor {:08X} after refreshing it.", a_weaponID, a_actorID);
                return;
            }
            spdlog::info("Refreshed the held weapon {:08X} of actor {:08X} (second try).", a_weaponID, a_actorID);
            return;
        }
        if (g_verboseLog) {
            spdlog::info("Refreshed the held weapon {:08X} of actor {:08X} so it shows its skin.", a_weaponID, a_actorID);
        }
    }

    // ---- investigation: does the model an actor holds carry the skin? ---------------
    // Read-only. For the weapon an actor holds, compares the mods the game built its model
    // from (the biped's copy) with the mods the weapon has now, and says whether the model
    // is attached, shown, and whether the actor has its weapon drawn.

    void LogHeldWeaponState(RuntimeFormID a_actorID, RuntimeFormID a_weaponID, RuntimeFormID a_modID, const char* a_label)
    {
        auto* actor = RE::TESForm::GetFormByID<RE::Actor>(a_actorID);
        if (!actor || actor->IsDeleted()) {
            spdlog::info("[held {:08X} {}] actor is gone.", a_actorID, a_label);
            return;
        }
        const bool drawn = actor->GetWeaponMagicDrawn();
        const bool has3D = actor->loadedData && actor->loadedData->data3D.get();
        const auto& biped = actor->GetBiped();
        if (!biped) {
            spdlog::info("[held {:08X} {}] drawn={} 3D={} - no biped data yet.", a_actorID, a_label, drawn, has3D);
            return;
        }
        bool found = false;
        for (auto slot = static_cast<int>(RE::BIPED_OBJECT::kWeaponHand); slot < static_cast<int>(RE::BIPED_OBJECT::kTotal); ++slot) {
            const auto& object = biped->object[slot];
            if (!object.parent.object || object.parent.object->GetFormID() != a_weaponID) {
                continue;
            }
            found = true;
            bool builtWithSkin = false;
            if (object.modExtra) {
                for (const auto& entry : SafeIndexData(object.modExtra)) {
                    builtWithSkin = builtWithSkin || (entry.objectID == a_modID && entry.disabled == 0);
                }
            }
            const auto* node = object.partClone.get();
            spdlog::info("[held {:08X} {}] drawn={} 3D={} biped slot {}: model built from mods that {} the skin; model {}{}.",
                a_actorID, a_label, drawn, has3D, slot, builtWithSkin ? "INCLUDE" : "do NOT include",
                node ? "attached" : "not attached", node ? (node->GetAppCulled() ? " (hidden)" : " (shown)") : "");
        }
        if (!found) {
            spdlog::info("[held {:08X} {}] drawn={} 3D={} - the biped holds no model of weapon {:08X}.", a_actorID, a_label, drawn, has3D, a_weaponID);
        }
    }

    void QueueHeldWeaponDiagnosis(RuntimeFormID a_actorID, RuntimeFormID a_weaponID, RuntimeFormID a_modID)
    {
        static std::atomic_uint32_t actors{ 0 };
        if (actors.fetch_add(1) >= 12) {
            return;  // enough samples; keeps the log and the waiting threads small
        }
        for (const int seconds : { 0, 2, 6, 15, 40 }) {
            std::thread([=]() {
                std::this_thread::sleep_for(std::chrono::seconds(seconds));
                if (const auto* tasks = F4SE::GetTaskInterface()) {
                    const auto label = fmt::format("+{}s", seconds);
                    tasks->AddTask([=]() {
                        RunGuarded("Held weapon diagnosis", [&] { LogHeldWeaponState(a_actorID, a_weaponID, a_modID, label.c_str()); });
                    });
                }
            }).detach();
        }
    }

    void QueueHeldWeaponRefresh(RuntimeFormID a_actorID, RuntimeFormID a_weaponID, RuntimeFormID a_modID)
    {
        if (const auto* tasks = F4SE::GetTaskInterface()) {
            // a little later, never inside the call that just changed the inventory
            tasks->AddTask([a_actorID, a_weaponID, a_modID]() {
                RunGuarded("Held weapon refresh", [&] { RefreshHeldWeapon(a_actorID, a_weaponID, a_modID); });
            });
        }
    }

    // ---- inventories (NPCs and containers) ------------------------------------
    //
    // Identical weapons in one inventory (the same weapon with the same mods, a skin aside)
    // form a group. A group of N copies has N fixed rolls. Copies that already carry a skin
    // use up rolls, so looking at the same inventory again - after a reload, or when weapons
    // have been added - never hands out more skins than the rolls allow.

    // Of a pile of identical weapons, at most this many are rolled (a safety limit
    // against a damaged stack count, far above anything the game hands out).
    constexpr std::uint32_t kMaxRolledCopies = 1024;

    struct PlannedSkin
    {
        std::uint64_t groupKey{ 0 };
        RE::TESBoundObject* object{ nullptr };
        RuntimeFormID weaponID{ 0 };
        std::uint32_t stackID{ 0 };
        std::uint32_t stackCount{ 1 };  // more than 1: the game splits one weapon off the stack
        RE::BGSMod::Attachment::Mod* mod{ nullptr };
        bool legendary{ false };
        bool equipped{ false };  // the actor is holding this weapon
    };

    struct WeaponGroup
    {
        struct Slot
        {
            RE::TESBoundObject* object{ nullptr };
            std::uint32_t stackID{ 0 };
            std::uint32_t count{ 0 };
            bool equipped{ false };
        };

        std::uint64_t key{ 0 };
        RuntimeFormID weaponID{ 0 };
        bool legendary{ false };
        std::uint32_t copies{ 0 };                    // with and without a skin
        std::vector<RuntimeFormID> existingSkins;     // one entry per copy that has a skin
        std::vector<const SkinCandidate*> eligible;   // skins an unskinned copy can take
        std::vector<Slot> unskinned;
    };

    // Decides which weapons of this inventory get which skin now. Nothing is changed here.
    [[nodiscard]] std::vector<PlannedSkin> PlanInventory(
        const RE::TESObjectREFR& a_owner,
        RE::BGSInventoryList& a_list,
        bool a_firstPass,
        std::unordered_set<std::uint64_t>& a_activeGroups,
        std::uint32_t& a_inspected,
        std::uint64_t a_salt)
    {
        std::vector<WeaponGroup> groups;
        std::unordered_map<std::uint64_t, std::size_t> groupIndex;

        {
            RE::BSAutoReadLock lock{ a_list.rwLock };
            for (auto& item : a_list.data) {
                auto* weapon = item.object ? item.object->As<RE::TESObjectWEAP>() : nullptr;
                const auto* candidates = FindCandidates(weapon);
                if (!candidates) {
                    continue;
                }

                std::uint32_t stackID = 0;
                for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get(), ++stackID) {
                    if (stack->count == 0) {
                        continue;
                    }
                    const auto* extra = stack->extra.get();
                    const auto attached = InspectAttachedMods(extra);
                    const auto key = InstanceKey(std::addressof(a_owner), weapon, extra, a_salt);

                    const auto [it, inserted] = groupIndex.try_emplace(key, groups.size());
                    if (inserted) {
                        auto& created = groups.emplace_back();
                        created.key = key;
                        created.weaponID = weapon->GetFormID();
                    }
                    auto& group = groups[it->second];
                    group.copies += stack->count;
                    a_inspected += stack->count;

                    if (attached.hasSkin) {
                        group.existingSkins.insert(group.existingSkins.end(), stack->count, attached.skinMod);
                    } else if (attached.parts == 0) {
                        // Parts not built yet (see ChooseSkin): leave it, a later trigger looks again.
                        NotePartlessSkip(std::addressof(a_owner), weapon, extra, "the inventory of");
                    } else {
                        NotePartsBuilt(std::addressof(a_owner), weapon);
                        if (group.unskinned.empty()) {
                            group.eligible = BuildEligibleCandidates(*candidates, attached);
                            group.legendary = attached.legendary;
                        }
                        group.unskinned.push_back({ item.object, stackID, stack->count, stack->IsEquipped() });
                    }
                }
            }
        }

        std::vector<PlannedSkin> plan;
        for (const auto& group : groups) {
            if (group.unskinned.empty() || group.eligible.empty()) {
                continue;
            }
            if (a_firstPass) {
                // Decided again only when the group has grown, or was replaced
                // (same size, fewer skins). A new group has no copies recorded.
                const std::scoped_lock lock(g_mainStateMutex);
                auto& decided = g_decidedCopies[group.key];
                const auto skinned = static_cast<std::uint32_t>(group.existingSkins.size());
                const bool grown = group.copies > decided.copies;
                const bool replaced = group.copies == decided.copies && skinned < decided.skinned;
                if (!grown && !replaced) {
                    continue;
                }
                decided = { group.copies, skinned };
                a_activeGroups.insert(group.key);
            } else if (!a_activeGroups.contains(group.key)) {
                continue;
            }

            // The fixed rolls of this group: copy 0, copy 1, ...
            const auto chance = group.legendary ? g_legendarySkinChance : g_normalSkinChance;
            std::vector<RE::BGSMod::Attachment::Mod*> wanted;
            const auto rolledCopies = std::min<std::uint32_t>(group.copies, kMaxRolledCopies);
            for (std::uint32_t copy = 0; copy < rolledCopies; ++copy) {
                const auto key = copy == 0 ? group.key : Mix(group.key + copy);
                if (RollForSkin(key, chance)) {
                    wanted.push_back(group.eligible[PickIndex(key, group.eligible.size())]->mod);
                }
            }

            // A copy that already has a skin uses up a roll: the roll for that same skin
            // if there is one, otherwise any roll.
            std::uint32_t unmatched = 0;
            for (const auto existing : group.existingSkins) {
                const auto match = std::ranges::find_if(wanted, [existing](const RE::BGSMod::Attachment::Mod* a_mod) {
                    return a_mod && a_mod->GetFormID() == existing;
                });
                if (match != wanted.end()) {
                    wanted.erase(match);
                } else {
                    ++unmatched;
                }
            }
            while (unmatched > 0 && !wanted.empty()) {
                wanted.pop_back();
                --unmatched;
            }

            if (a_firstPass) {
                // for the log summary: unskinned copies rolled, and how many won
                std::uint32_t rolledNow = 0;
                for (const auto& slot : group.unskinned) {
                    rolledNow += slot.count;
                }
                rolledNow = std::min(rolledNow, rolledCopies);
                g_weaponsRolled += rolledNow;
                g_weaponsWon += std::min<std::uint32_t>(rolledNow, static_cast<std::uint32_t>(wanted.size()));
            }

            std::size_t next = 0;
            for (const auto& slot : group.unskinned) {
                for (std::uint32_t i = 0; i < slot.count && next < wanted.size(); ++i) {
                    plan.push_back({ group.key, slot.object, group.weaponID, slot.stackID, slot.count,
                        wanted[next++], group.legendary, slot.equipped });
                }
            }
        }
        return plan;
    }

    // How many copies of the weapon carry the given mod.
    [[nodiscard]] std::uint32_t CountWithMod(
        RE::BGSInventoryList& a_list,
        const RE::TESBoundObject* a_object,
        RuntimeFormID a_modID)
    {
        std::uint32_t total = 0;
        RE::BSAutoReadLock lock{ a_list.rwLock };
        for (auto& item : a_list.data) {
            if (item.object != a_object) {
                continue;
            }
            for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
                const auto* extra = stack->extra.get();
                const auto* objectInstance = extra ? extra->GetByType<RE::BGSObjectInstanceExtra>() : nullptr;
                if (!objectInstance) {
                    continue;
                }
                for (const auto& entry : SafeIndexData(objectInstance)) {
                    if (entry.objectID == a_modID && entry.disabled == 0) {
                        total += stack->count;
                        break;
                    }
                }
            }
        }
        return total;
    }

    // The stack is still what the plan saw: same size, no skin.
    [[nodiscard]] bool StackIsAsPlanned(RE::BGSInventoryList& a_list, const PlannedSkin& a_planned)
    {
        RE::BSAutoReadLock lock{ a_list.rwLock };
        for (auto& item : a_list.data) {
            if (item.object != a_planned.object) {
                continue;
            }
            const auto* stack = FindStack(item, a_planned.stackID);
            return stack && stack->count == a_planned.stackCount && !InspectAttachedMods(stack->extra.get()).hasSkin;
        }
        return false;
    }

    // A menu that lists another inventory is open. Splitting a stack under it could leave
    // the menu pointing at the wrong stack, so that waits until the menu closes.
    [[nodiscard]] bool InventoryMenuOpen()
    {
        const auto* ui = RE::UI::GetSingleton();
        return ui && (ui->GetMenuOpen("ContainerMenu") || ui->GetMenuOpen("BarterMenu"));
    }

    void ProcessInventoryOwner(RE::TESObjectREFR* a_reference)
    {
        if (!a_reference || a_reference->IsDeleted() || g_candidates.empty()) {
            return;
        }

        const auto referenceID = a_reference->GetFormID();
        if (referenceID == kPlayerRefID) {
            return;  // Never modify the player's carried inventory.
        }
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (player && a_reference == static_cast<RE::TESObjectREFR*>(player)) {
            return;
        }

        const bool isActor = a_reference->GetFormType() == RE::ENUM_FORM_ID::kACHR;
        const auto* base = a_reference->GetObjectReference();
        const bool isContainer = base && base->GetFormType() == RE::ENUM_FORM_ID::kCONT;
        if (!isActor && !isContainer) {
            return;
        }
        // Containers created during play are ones you built: yours.
        if (isContainer && (referenceID >> 24) == 0xFF) {
            return;
        }
        // Anything you have put an item into is yours too. A vendor's stock is not:
        // what you sell there is the vendor's.
        const bool vendorStock = g_skinVendorStock && isContainer && IsVendorChest(referenceID);
        if (!vendorStock && IsPlayerTouched(referenceID)) {
            return;
        }
        // Companions are yours. Remember them, so they stay protected after they are dismissed.
        if (isActor && !g_companionFactions.empty() && IsCompanion(static_cast<RE::Actor&>(*a_reference))) {
            {
                const std::scoped_lock lock(g_playerTouchedMutex);
                g_playerTouched.insert(referenceID);
            }
            if (g_verboseLog) {
                spdlog::info("Actor {:08X} is your companion: its weapons will be left alone.", referenceID);
            }
            return;
        }

        // Containers often have no inventory until someone looks into them. Watch
        // this one: a timer looks again until the game has built the inventory.
        auto* list = a_reference->inventoryList;
        if (!list) {
            const std::scoped_lock lock(g_pendingMutex);
            if (g_watchedOwners.size() < kMaxWatchedOwners) {
                g_watchedOwners.try_emplace(referenceID, 0u);
            }
            return;
        }

        const auto restockDay = vendorStock ? VendorRestockDay(referenceID) : 0;
        if (vendorStock && g_verboseLog) {
            spdlog::info("Vendor container {:08X}: last restock day {}.", referenceID, restockDay);
        }
        constexpr int kMaxPasses = 64;
        const char* ownerKind = isActor ? "actor" : "container";
        std::unordered_set<std::uint64_t> activeGroups;
        std::unordered_set<std::uint64_t> undecidedGroups;  // to be looked at again next time
        std::unordered_map<std::uint64_t, std::uint32_t> appliedByGroup;
        std::uint32_t inspectedWeapons = 0;
        std::uint32_t appliedSkins = 0;
        bool waitingForMenu = false;
        bool unfinished = false;

        for (int pass = 0; pass < kMaxPasses; ++pass) {
            std::uint32_t inspected = 0;
            auto plan = PlanInventory(*a_reference, *list, pass == 0, activeGroups, inspected, restockDay);
            if (pass == 0) {
                inspectedWeapons = inspected;
            }
            if (plan.empty()) {
                unfinished = false;
                break;
            }

            // Whole weapons first, highest stack first, so a write can never shift a stack
            // that is still to be written. Stacks that must be split come last, and only one
            // split per weapon per pass: after a split the inventory is read again.
            std::ranges::sort(plan, [](const PlannedSkin& a, const PlannedSkin& b) {
                if ((a.stackCount > 1) != (b.stackCount > 1)) {
                    return a.stackCount == 1;
                }
                return a.stackID > b.stackID;
            });

            bool again = false;
            std::unordered_set<const RE::TESBoundObject*> splitThisPass;
            for (const auto& planned : plan) {
                if (!activeGroups.contains(planned.groupKey)) {
                    continue;  // given up on, or waiting, earlier in this pass
                }
                const bool split = planned.stackCount > 1;
                if (split) {
                    if (!g_skinStackedWeapons) {
                        continue;
                    }
                    if (InventoryMenuOpen()) {
                        waitingForMenu = true;
                        activeGroups.erase(planned.groupKey);
                        undecidedGroups.insert(planned.groupKey);
                        continue;
                    }
                    if (!splitThisPass.insert(planned.object).second) {
                        again = true;
                        continue;
                    }
                }
                if (!StackIsAsPlanned(*list, planned)) {
                    again = true;  // the inventory changed under us: read it again
                    continue;
                }

                const auto modID = planned.mod->GetFormID();
                const auto before = CountWithMod(*list, planned.object, modID);
                bool success = false;
                RE::BGSInventoryItem::CheckStackIDFunctor compare(planned.stackID);
                // Attach index 0, as Papyrus AttachMod/AttachModToInventoryItem use.
                RE::BGSInventoryItem::ModifyModDataFunctor modify(planned.mod, 0, true, &success);
                list->FindAndWriteStackDataForItem(planned.object, compare, modify);
                const auto after = CountWithMod(*list, planned.object, modID);
                if (split) {
                    again = true;
                }

                if (success && after > before) {
                    appliedSkins += after - before;
                    appliedByGroup[planned.groupKey] += after - before;
                    g_triggerCounts[static_cast<std::size_t>(g_currentTrigger)].skins += after - before;
                    if (after - before > 1) {
                        spdlog::warn(
                            "The game gave skin OMOD {:08X} to a whole stack of {} weapons {:08X} ({} {:08X}) instead of one. "
                            "Set SkinStackedWeapons=0 if this keeps happening.",
                            modID, after - before, planned.weaponID, ownerKind, referenceID);
                    }
                    if (isActor && !split && g_debugHeldWeapons) {
                        spdlog::info("[held {:08X}] skin applied to weapon {:08X}: the actor {} it at that moment.",
                            referenceID, planned.weaponID, planned.equipped ? "was holding" : "was NOT holding");
                        if (planned.equipped) {
                            QueueHeldWeaponDiagnosis(referenceID, planned.weaponID, modID);
                        }
                    }
                    if (isActor && !split && planned.equipped && g_refreshHeldWeapons) {
                        QueueHeldWeaponRefresh(referenceID, planned.weaponID, modID);
                    }
                    spdlog::info(
                        "Applied {} skin OMOD {:08X} [{}] to inventory weapon {:08X} ({} {:08X}, base {:08X}){}; found by: {}.",
                        planned.legendary ? "legendary" : "normal",
                        modID,
                        SourceFile(planned.mod),
                        planned.weaponID,
                        ownerKind,
                        referenceID,
                        base ? base->GetFormID() : 0,
                        split ? ", taken from a stack" : "",
                        kTriggerNames[static_cast<std::size_t>(g_currentTrigger)]);
                } else {
                    // Do not try this group again in this check; the next check may.
                    activeGroups.erase(planned.groupKey);
                    spdlog::warn(
                        "Engine did not attach skin OMOD {:08X} to inventory weapon {:08X} ({} {:08X}).",
                        modID,
                        planned.weaponID,
                        ownerKind,
                        referenceID);
                }
            }

            unfinished = again;
            if (!again) {
                break;
            }
        }

        if (unfinished) {
            // Ran out of passes: the groups still being worked on are finished at the next check.
            undecidedGroups.insert(activeGroups.begin(), activeGroups.end());
        }
        if (!appliedByGroup.empty() || !undecidedGroups.empty()) {
            const std::scoped_lock lock(g_mainStateMutex);
            for (const auto& [key, applied] : appliedByGroup) {
                if (const auto it = g_decidedCopies.find(key); it != g_decidedCopies.end()) {
                    it->second.skinned += applied;
                }
            }
            for (const auto key : undecidedGroups) {
                g_decidedCopies.erase(key);
            }
        }
        if (unfinished && appliedSkins > 0) {
            QueueReference(referenceID, Trigger::kContinued);  // a large pile: carry on next frame
        }
        if (waitingForMenu) {
            const std::scoped_lock lock(g_pendingMutex);
            g_waitingForMenuClose.insert(referenceID);
        }

        if (g_verboseLog && inspectedWeapons > 0) {
            spdlog::info(
                "Inventory pass for {} {:08X}: looked at {} weapons; applied {} skins{}.",
                ownerKind,
                referenceID,
                inspectedWeapons,
                appliedSkins,
                waitingForMenu ? "; stacked weapons wait until the menu closes" : "");
        }
    }

    // ---- weapons placed in the world ----------------------------------------

    void ProcessWorldWeaponReference(RE::TESObjectREFR* a_reference)
    {
        if (!a_reference || a_reference->IsDeleted()) {
            return;
        }

        const auto referenceID = a_reference->GetFormID();
        // Only references placed by a plugin. References created during play
        // (FFxxxxxx) are dropped weapons, including ones you dropped.
        if (referenceID == 0 || (referenceID >> 24) == 0xFF) {
            return;
        }

        auto* weapon = a_reference->GetObjectReference() ?
            a_reference->GetObjectReference()->As<RE::TESObjectWEAP>() : nullptr;
        if (!weapon || (weapon->swapForm && !g_skinSwappedWeapons)) {
            return;
        }

        const auto* candidates = FindCandidates(weapon);
        if (!candidates) {
            if (g_verboseLog) {
                bool firstTime = false;
                {
                    const std::scoped_lock lock(g_mainStateMutex);
                    firstTime = g_loggedUnmatchedWeapons.insert(weapon->GetFormID()).second;
                }
                if (firstTime) {
                    spdlog::info("Weapon {:08X} has no skins made for it.", weapon->GetFormID());
                }
            }
            return;
        }

        bool legendary = false;
        const auto* selected = ChooseSkin(a_reference, weapon, a_reference->extraList.get(), *candidates, legendary);
        if (!selected) {
            return;
        }

        // Was the model already built? Then it was built without the skin.
        const bool modelShown = a_reference->Get3D() != nullptr;

        // Attach index 0, as Papyrus ObjectReference.AttachMod uses by default.
        const bool applied = RE::BGSObjectInstanceExtra::AttachModToReference(
            *a_reference,
            *selected->mod,
            0,
            0);

        if (applied) {
            const bool rebuilt = modelShown && g_refreshWorldWeapons;
            if (rebuilt) {
                a_reference->UpdateReference3D();
            }
            // Does the weapon carry the skin now? (3.1.0 gave one world weapon its skin twice.)
            const bool kept = InspectAttachedMods(a_reference->extraList.get()).hasSkin;
            bool again = false;
            {
                const std::scoped_lock lock(g_mainStateMutex);
                again = !g_skinnedWorldReferences.insert(referenceID).second;
            }
            g_triggerCounts[static_cast<std::size_t>(g_currentTrigger)].skins += 1;
            spdlog::info(
                "Applied {} skin OMOD {:08X} [{}] to world weapon {:08X} (reference {:08X}); its model was {}; "
                "the weapon {} the skin afterwards{}; found by: {}.",
                legendary ? "legendary" : "normal",
                selected->mod->GetFormID(),
                SourceFile(selected->mod),
                weapon->GetFormID(),
                referenceID,
                !modelShown ? "not built yet" : rebuilt ? "already built: asked the game to rebuild it" : "already built",
                kept ? "carries" : "does NOT carry",
                again ? " (this reference got a skin before in this session: the game did not keep it)" : "",
                kTriggerNames[static_cast<std::size_t>(g_currentTrigger)]);
        } else {
            spdlog::warn("Engine rejected skin OMOD {:08X} for world weapon {:08X} (reference {:08X}).",
                selected->mod->GetFormID(), weapon->GetFormID(), referenceID);
        }
    }

    // ---- event plumbing ----------------------------------------------------

    template <class F>
    void RunGuarded(const char* a_what, F&& a_func)
    {
        try {
            a_func();
        } catch (const std::exception& e) {
            spdlog::error("{} failed safely: {}", a_what, e.what());
        } catch (...) {
            spdlog::error("{} failed with an unknown exception.", a_what);
        }
    }

    // A vendor keeps its stock in a container somewhere else, which never loads and is
    // never activated. It is reached through the vendor: when the vendor loads or you
    // talk to them, their stock is looked at (and watched, if it is not built yet).
    void QueueVendorChest(RE::TESObjectREFR* a_reference)
    {
        if (!a_reference || a_reference->GetFormType() != RE::ENUM_FORM_ID::kACHR) {
            return;
        }
        const auto* faction = static_cast<RE::Actor*>(a_reference)->vendorFaction;
        const auto* chest = faction ? faction->vendorData.merchantContainer : nullptr;
        if (!chest) {
            return;
        }
        const auto chestID = chest->GetFormID();
        bool added = false;
        {
            const std::scoped_lock lock(g_playerTouchedMutex);
            added = g_vendorChests.insert_or_assign(chestID, faction).second;
        }
        if (added && g_verboseLog) {
            spdlog::info("Container {:08X} holds the stock of vendor {:08X}.", chestID, a_reference->GetFormID());
        }
        QueueReference(chestID, Trigger::kVendor);
    }

    void ProcessReference(RuntimeFormID a_formID, Trigger a_trigger)
    {
        if (!g_initialized || g_loadingSave) {
            return;
        }
        auto* reference = RE::TESForm::GetFormByID<RE::TESObjectREFR>(a_formID);
        if (!reference) {
            return;
        }
        g_currentTrigger = a_trigger;
        ++g_triggerCounts[static_cast<std::size_t>(a_trigger)].looks;
        RunGuarded("World weapon skin pass", [&] { ProcessWorldWeaponReference(reference); });
        RunGuarded("Inventory skin pass", [&] { ProcessInventoryOwner(reference); });
        if (g_skinVendorStock) {
            RunGuarded("Vendor stock", [&] { QueueVendorChest(reference); });
        }
    }

    // Engine events can arrive mid-load or on other threads. The work is done
    // on F4SE's main-thread task queue, and the reference is looked up again
    // by form ID when it runs.
    void DrainPendingReferences()
    {
        std::vector<std::pair<RuntimeFormID, Trigger>> pending;
        {
            const std::scoped_lock lock(g_pendingMutex);
            pending.swap(g_pendingReferences);
            g_pendingSet.clear();
            g_drainQueued = false;
        }
        for (const auto& [formID, trigger] : pending) {
            ProcessReference(formID, trigger);
        }
    }

    // Several events for the same reference in one frame are looked at once.
    void QueueReference(RuntimeFormID a_formID, Trigger a_trigger)
    {
        if (a_formID == 0) {
            return;
        }
        const auto* tasks = F4SE::GetTaskInterface();
        if (!tasks) {
            ProcessReference(a_formID, a_trigger);
            return;
        }
        bool startDrain = false;
        {
            const std::scoped_lock lock(g_pendingMutex);
            if (!g_pendingSet.insert(a_formID).second) {
                return;
            }
            g_pendingReferences.emplace_back(a_formID, a_trigger);
            startDrain = !g_drainQueued;
            g_drainQueued = true;
        }
        if (startDrain) {
            tasks->AddTask([]() { DrainPendingReferences(); });
        }
    }

    void ProcessDeferredReferences(const char* a_reason)
    {
        std::vector<RuntimeFormID> deferred;
        {
            const std::scoped_lock lock(g_deferredReferencesMutex);
            deferred.swap(g_deferredReferences);
            g_loadingSave = false;
        }
        if (!g_initialized) {
            return;
        }
        std::ranges::sort(deferred);
        const auto [first, last] = std::ranges::unique(deferred);
        deferred.erase(first, last);
        if (!deferred.empty()) {
            spdlog::info("{}: checking {} references that loaded with the save.", a_reason, deferred.size());
        }
        for (const auto formID : deferred) {
            QueueReference(formID, Trigger::kSaveLoaded);
        }
    }

    // While a save is loading the reference is kept for later (see g_loadingSave).
    void QueueOrDefer(RuntimeFormID a_formID, Trigger a_trigger)
    {
        if (g_loadingSave) {
            const std::scoped_lock lock(g_deferredReferencesMutex);
            // re-check under the lock: the load may just have finished
            if (g_loadingSave) {
                g_deferredReferences.push_back(a_formID);
                return;
            }
        }
        QueueReference(a_formID, a_trigger);
    }

    class ObjectLoadedSink final : public RE::BSTEventSink<RE::TESObjectLoadedEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(
            const RE::TESObjectLoadedEvent& a_event,
            RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
        {
            if (!g_initialized) {
                return RE::BSEventNotifyControl::kContinue;
            }
            if (!a_event.loaded) {
                // unloaded: nobody can look into it now
                const std::scoped_lock lock(g_pendingMutex);
                g_watchedOwners.erase(a_event.formID);
                return RE::BSEventNotifyControl::kContinue;
            }
            QueueOrDefer(a_event.formID, Trigger::kLoaded);
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // The actors, containers and placed weapons of a cell, as soon as the cell is
    // attached: earlier than their models, so most models are built with the skin.
    class CellAttachSink final : public RE::BSTEventSink<RE::CellAttachDetachEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(
            const RE::CellAttachDetachEvent& a_event,
            RE::BSTEventSource<RE::CellAttachDetachEvent>*) override
        {
            if (!g_initialized || !a_event.cell) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const auto type = a_event.type.get();
            if (type != RE::CellAttachDetachEvent::EVENT_TYPE::kPreAttach &&
                type != RE::CellAttachDetachEvent::EVENT_TYPE::kPostAttach) {
                return RE::BSEventNotifyControl::kContinue;
            }

            std::vector<RuntimeFormID> found;
            {
                RE::BSAutoLock lock{ a_event.cell->spinLock };
                for (const auto& entry : a_event.cell->references) {
                    auto* reference = entry.get();
                    if (!reference) {
                        continue;
                    }
                    bool wanted = reference->GetFormType() == RE::ENUM_FORM_ID::kACHR;
                    if (!wanted) {
                        const auto* base = reference->GetObjectReference();
                        wanted = base && (base->GetFormType() == RE::ENUM_FORM_ID::kCONT ||
                                          base->GetFormType() == RE::ENUM_FORM_ID::kWEAP);
                    }
                    if (wanted) {
                        found.push_back(reference->GetFormID());
                    }
                }
            }
            for (const auto formID : found) {
                QueueOrDefer(formID, Trigger::kCellAttach);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // Containers frequently build their inventory list only when opened, so
    // also check a container (or corpse) when it is activated.
    class ActivateSink final : public RE::BSTEventSink<RE::TESActivateEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(
            const RE::TESActivateEvent& a_event,
            RE::BSTEventSource<RE::TESActivateEvent>*) override
        {
            if (!g_initialized || g_loadingSave) {
                return RE::BSEventNotifyControl::kContinue;
            }
            if (const auto* reference = a_event.objectActivated.get()) {
                QueueReference(reference->GetFormID(), Trigger::kActivated);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // Remembers every actor and container you put an item into, and looks again at
    // any other inventory a weapon is added to.
    class ContainerChangedSink final : public RE::BSTEventSink<RE::TESContainerChangedEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(
            const RE::TESContainerChangedEvent& a_event,
            RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
        {
            if (g_loadingSave || a_event.newContainerFormID == 0 || a_event.newContainerFormID == kPlayerRefID) {
                return RE::BSEventNotifyControl::kContinue;
            }
            if (a_event.oldContainerFormID != kPlayerRefID) {
                // A weapon that can take a skin arrived in someone else's inventory
                // (death items, items added by scripts, things an NPC picked up).
                if (g_initialized && a_event.itemCount > 0 && g_candidates.contains(a_event.baseObjectFormID)) {
                    QueueReference(a_event.newContainerFormID, Trigger::kItemAdded);
                }
                return RE::BSEventNotifyControl::kContinue;
            }
            bool added = false;
            {
                const std::scoped_lock lock(g_playerTouchedMutex);
                if (g_skinVendorStock && g_vendorChests.contains(a_event.newContainerFormID)) {
                    return RE::BSEventNotifyControl::kContinue;  // sold to a vendor: the vendor's now
                }
                added = g_playerTouched.insert(a_event.newContainerFormID).second;
            }
            if (added && g_verboseLog) {
                spdlog::info("You put an item into {:08X}: its weapons will be left alone from now on.",
                    a_event.newContainerFormID);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // Death items are added when an actor dies.
    class DeathSink final : public RE::BSTEventSink<RE::TESDeathEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(
            const RE::TESDeathEvent& a_event,
            RE::BSTEventSource<RE::TESDeathEvent>*) override
        {
            if (!g_initialized || g_loadingSave || !a_event.dead) {
                return RE::BSEventNotifyControl::kContinue;
            }
            if (const auto* reference = a_event.actorDying.get()) {
                QueueReference(reference->GetFormID(), Trigger::kDeath);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    // Stacked weapons are not split while a container menu is open; do it when it closes.
    class MenuSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(
            const RE::MenuOpenCloseEvent& a_event,
            RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
        {
            if (a_event.opening || !g_initialized || g_loadingSave) {
                return RE::BSEventNotifyControl::kContinue;
            }
            const std::string_view name{ a_event.menuName.c_str() };
            if (name != "ContainerMenu"sv && name != "BarterMenu"sv) {
                return RE::BSEventNotifyControl::kContinue;
            }
            std::unordered_set<RuntimeFormID> waiting;
            {
                const std::scoped_lock lock(g_pendingMutex);
                waiting.swap(g_waitingForMenuClose);
            }
            for (const auto formID : waiting) {
                QueueReference(formID, Trigger::kMenuClosed);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    ObjectLoadedSink g_objectLoadedSink;
    ActivateSink g_activateSink;
    ContainerChangedSink g_containerChangedSink;
    DeathSink g_deathSink;
    MenuSink g_menuSink;
    CellAttachSink g_cellAttachSink;

    void ForgetSessionState()
    {
        {
            const std::scoped_lock lock(g_mainStateMutex);
            g_decidedCopies.clear();
        }
        const std::scoped_lock lock(g_pendingMutex);
        g_waitingForMenuClose.clear();
        g_watchedOwners.clear();
    }

    // ---- owners without an inventory yet ---------------------------------------

    // Main thread. Looks at every watched owner whose inventory the game has built
    // by now: at once, and again about half a second and one and a half seconds
    // later in case the game was still filling it.
    void CheckWatchedOwners()
    {
        std::vector<RuntimeFormID> watched;
        {
            const std::scoped_lock lock(g_pendingMutex);
            g_watchTaskQueued = false;
            watched.reserve(g_watchedOwners.size());
            for (const auto& entry : g_watchedOwners) {
                watched.push_back(entry.first);
            }
        }
        if (!g_initialized || g_loadingSave) {
            return;
        }

        std::vector<RuntimeFormID> ready;
        std::vector<RuntimeFormID> gone;
        for (const auto formID : watched) {
            auto* reference = RE::TESForm::GetFormByID<RE::TESObjectREFR>(formID);
            if (!reference || reference->IsDeleted()) {
                gone.push_back(formID);
            } else if (reference->inventoryList) {
                ready.push_back(formID);
            }
        }

        std::vector<RuntimeFormID> lookNow;
        {
            const std::scoped_lock lock(g_pendingMutex);
            for (const auto formID : gone) {
                g_watchedOwners.erase(formID);
            }
            for (const auto formID : ready) {
                const auto it = g_watchedOwners.find(formID);
                if (it == g_watchedOwners.end()) {
                    continue;
                }
                const auto tick = it->second++;
                if (tick == 0 || tick == 3 || tick == 10) {
                    lookNow.push_back(formID);
                }
                if (tick >= 10) {
                    g_watchedOwners.erase(it);
                }
            }
        }
        for (const auto formID : lookNow) {
            ProcessReference(formID, Trigger::kWatched);
        }
    }

    void StartWatchTimer()
    {
        std::thread([]() {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                if (!g_initialized || g_loadingSave) {
                    continue;
                }
                {
                    const std::scoped_lock lock(g_pendingMutex);
                    if (g_watchedOwners.empty() || g_watchTaskQueued) {
                        continue;
                    }
                    g_watchTaskQueued = true;
                }
                if (const auto* tasks = F4SE::GetTaskInterface()) {
                    tasks->AddTask([]() { RunGuarded("Watched inventories", [] { CheckWatchedOwners(); }); });
                } else {
                    const std::scoped_lock lock(g_pendingMutex);
                    g_watchTaskQueued = false;
                }
            }
        }).detach();
    }

    // The stock containers of all vendor factions, known from the start.
    void CollectVendorChests()
    {
        auto* handler = RE::TESDataHandler::GetSingleton();
        if (!handler) {
            return;
        }
        std::size_t count = 0;
        {
            const std::scoped_lock lock(g_playerTouchedMutex);
            for (const auto* faction : handler->GetFormArray<RE::TESFaction>()) {
                const auto* chest = faction ? faction->vendorData.merchantContainer : nullptr;
                if (chest) {
                    g_vendorChests.insert_or_assign(chest->GetFormID(), faction);
                }
            }
            count = g_vendorChests.size();
        }
        spdlog::info("Vendor stock: {} vendor containers known at startup; others are learned from the vendors you meet.", count);
    }

    template <class Event, class Sink>
    bool InstallSink(Sink& a_sink, const char* a_name)
    {
        auto* source = Event::GetEventSource();
        if (!source) {
            spdlog::error("{} events are unavailable.", a_name);
            return false;
        }
        source->RegisterSink(std::addressof(a_sink));
        return true;
    }
}

bool SkinRandomizer::RegisterSerialization(const F4SE::SerializationInterface* a_interface)
{
    if (!a_interface || a_interface->Version() < F4SE::SerializationInterface::kVersion) {
        spdlog::critical("F4SE serialization interface is unavailable or too old.");
        return false;
    }

    g_seed = NewSeed();

    // CommonLibF4RD exposes GetSerializationInterface() as a const pointer,
    // but its SetUniqueID wrapper is (incorrectly) declared non-const even
    // though it only forwards to F4SE's registration function and does not
    // mutate the wrapper object. Keep the const API contract and remove the
    // qualifier only for this logically-const registration call.
    auto* mutableInterface = const_cast<F4SE::SerializationInterface*>(a_interface);
    mutableInterface->SetUniqueID(kSerializationUniqueID);
    a_interface->SetSaveCallback(SaveState);
    a_interface->SetLoadCallback(LoadState);
    a_interface->SetRevertCallback(RevertState);
    spdlog::info("Registered F4SE save data (roll seed and the inventories you have used).");
    return true;
}

void SkinRandomizer::OnGameDataReady()
{
    static bool started = false;
    if (started) {
        return;
    }
    started = true;

    LoadConfig();
    RunGuarded("Companion factions", [] { ResolveCompanionFactions(); });
    RunGuarded("Skin discovery", [] { DiscoverSkins(); });
    if (g_candidates.empty()) {
        spdlog::warn("No usable weapon skins found. Nothing will be changed.");
        return;
    }

    // Registry is complete; let the sinks act on events from now on.
    g_initialized = true;
    const bool loaded = InstallSink<RE::TESObjectLoadedEvent>(g_objectLoadedSink, "Object-loaded");
    const bool activate = InstallSink<RE::TESActivateEvent>(g_activateSink, "Activate");
    const bool changed = InstallSink<RE::TESContainerChangedEvent>(g_containerChangedSink, "Container-changed");
    const bool death = InstallSink<RE::TESDeathEvent>(g_deathSink, "Death");
    bool cells = false;
    if (g_checkCellsOnAttach) {
        RunGuarded("Cell-attach listener", [&] {
            RE::CellAttachDetachEventSource::CellAttachDetachEventSourceSingleton::GetSingleton()
                .source.RegisterSink(std::addressof(g_cellAttachSink));
            cells = true;
        });
    }
    if (g_skinVendorStock) {
        RunGuarded("Vendor containers", [] { CollectVendorChests(); });
    }
    StartWatchTimer();
    bool menus = false;
    if (auto* ui = RE::UI::GetSingleton()) {
        ui->RegisterSink<RE::MenuOpenCloseEvent>(std::addressof(g_menuSink));
        menus = true;
    }
    spdlog::info(
        "Randomizer ready. Normal skin chance: {}%; legendary skin chance: {}%; CosmeticOnly={}; "
        "SkinStackedWeapons={}; SkinVendorStock={}; SkinWeaponsWithOwnSwap={}; RefreshHeldWeapons={}; "
        "RefreshWorldWeapons={}; VerboseLog={}. "
        "Listeners: cell-attach {}, object-loaded {}, activate {}, container-changed {}, death {}, menus {}.",
        g_normalSkinChance,
        g_legendarySkinChance,
        g_cosmeticOnly ? 1 : 0,
        g_skinStackedWeapons ? 1 : 0,
        g_skinVendorStock ? 1 : 0,
        g_skinSwappedWeapons ? 1 : 0,
        g_refreshHeldWeapons ? 1 : 0,
        g_refreshWorldWeapons ? 1 : 0,
        g_verboseLog ? 1 : 0,
        cells ? "on" : (g_checkCellsOnAttach ? "OFF" : "off (CheckCellsOnAttach=0)"),
        loaded ? "on" : "OFF",
        activate ? "on" : "OFF",
        changed ? "on" : "OFF",
        death ? "on" : "OFF",
        menus ? "on" : "OFF");
    if (!changed) {
        spdlog::warn("Without container-changed events the plugin cannot tell which inventories are yours.");
    }
}

void SkinRandomizer::OnPreLoadGame()
{
    g_loadingSave = true;
    ForgetSessionState();
}

void SkinRandomizer::OnPostLoadGame()
{
    ProcessDeferredReferences("Save loaded");
}

void SkinRandomizer::OnNewGame()
{
    ForgetSessionState();
    ProcessDeferredReferences("New game");
}
